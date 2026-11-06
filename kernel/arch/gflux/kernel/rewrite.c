// SPDX-License-Identifier: GPL-2.0
/* Native implementation of Flux's syscall/red-zone rewrite policy. Instruction
 * fields come from Linux's x86 decoder, already used by gFlux's XOL path.
 * Records are owned by Linux mm_context, never an implicit host address space.
 */
#include <linux/init.h>
#include <linux/list.h>
#include <linux/bitmap.h>
#include <linux/refcount.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/uaccess.h>
#include <asm/gflux-rewrite-api.h>

#include <asm/exception.h>
#include <asm/exec_image.h>
#include <asm/mm_probe.h>
#include <asm/rewrite.h>
#include <asm/insn.h>
#include <asm/insn_compat.h>
#include <asm/ptrace.h>
#include <asm/sections.h>
#include <asm/seed.h>
#include <asm/unaligned.h>
#include <asm/xol.h>
#include <asm/cpuid.h>
#include <asm/processor-flags.h>

#include <uapi/gflux/mpk.h>

enum patch_kind {
	PATCH_SYSCALL, PATCH_REDZONE, PATCH_FORBIDDEN,
	PATCH_MOV_IMM32, PATCH_CMP64_RIP,
};
struct rewrite_patch {
	unsigned long offset;
	u8 length, kind, bytes[MAX_INSN_SIZE];
};
struct rewrite_plan {
	struct rewrite_patch *patches;
	size_t count, capacity;
};

/* Cache only local instruction decoding, never a mapping admission or its
 * neighbor decisions. Image builders have private, page-aligned byte copies.
 * The exact original bytes are compared on every hit; no inode, path, hash,
 * or caller immutability promise substitutes for that comparison. Patches
 * contain offsets and fixed gate bytes, so page-aligned ASLR does not change
 * this local result. Each caller receives its own mutable plan.
 */
#define ANALYSIS_CACHE_BYTES (32UL * 1024 * 1024)
#define ANALYSIS_CACHE_ENTRIES 64
struct analysis_cache_entry {
	struct list_head link;
	u8 *code;
	struct rewrite_patch *patches;
	size_t length, count, bytes;
	int error;
};
static LIST_HEAD(analysis_cache);
static DEFINE_MUTEX(analysis_cache_lock);
static size_t analysis_cache_bytes, analysis_cache_entries;

static void free_analysis_entry(struct analysis_cache_entry *entry)
{
	kvfree(entry->patches);
	kvfree(entry->code);
	kfree(entry);
}

static bool copy_cached_analysis(const u8 *code, size_t length,
				 struct rewrite_plan *plan, int *error)
{
	struct analysis_cache_entry *entry;
	bool found = false;

	mutex_lock(&analysis_cache_lock);
	list_for_each_entry(entry, &analysis_cache, link) {
		if (entry->length != length || memcmp(entry->code, code, length))
			continue;
		if (entry->count) {
			struct rewrite_patch *patches = kvmalloc_array(entry->count,
						       sizeof(*patches), GFP_KERNEL);

			/* Cache allocation failure retains the normal decoder path. */
			if (!patches)
				break;
			memcpy(patches, entry->patches, entry->count * sizeof(*patches));
			plan->patches = patches;
			plan->count = plan->capacity = entry->count;
		}
		*error = entry->error;
		list_move(&entry->link, &analysis_cache);
		found = true;
		break;
	}
	mutex_unlock(&analysis_cache_lock);
	return found;
}

static void cache_analysis(const u8 *code, size_t length,
			   const struct rewrite_plan *plan, int error)
{
	struct analysis_cache_entry *entry, *other;
	size_t count = error ? 0 : plan->count, patch_bytes, bytes;

	/* Only a decoded plan or the deterministic native-fallback decision is
	 * reusable. Transient allocation errors must not become persistent.
	 */
	if ((error && error != -ENOEXEC) ||
	    check_mul_overflow(count, sizeof(*plan->patches), &patch_bytes) ||
	    check_add_overflow(length, patch_bytes, &bytes) ||
	    check_add_overflow(bytes, sizeof(*entry), &bytes) ||
	    bytes > ANALYSIS_CACHE_BYTES)
		return;
	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry)
		return;
	entry->code = kvmalloc(length, GFP_KERNEL);
	if (!entry->code)
		goto fail;
	memcpy(entry->code, code, length);
	if (count) {
		entry->patches = kvmalloc(patch_bytes, GFP_KERNEL);
		if (!entry->patches)
			goto fail;
		memcpy(entry->patches, plan->patches, patch_bytes);
	}
	entry->length = length;
	entry->count = count;
	entry->bytes = bytes;
	entry->error = error;
	mutex_lock(&analysis_cache_lock);
	/* Another builder may have decoded the same bytes while we ran. */
	list_for_each_entry(other, &analysis_cache, link) {
		if (other->length == length && !memcmp(other->code, code, length)) {
			list_move(&other->link, &analysis_cache);
			mutex_unlock(&analysis_cache_lock);
			goto fail;
		}
	}
	while (analysis_cache_bytes > ANALYSIS_CACHE_BYTES - bytes ||
	       analysis_cache_entries >= ANALYSIS_CACHE_ENTRIES) {
		other = list_last_entry(&analysis_cache, struct analysis_cache_entry, link);
		list_del(&other->link);
		analysis_cache_bytes -= other->bytes;
		analysis_cache_entries--;
		free_analysis_entry(other);
	}
	list_add(&entry->link, &analysis_cache);
	analysis_cache_bytes += bytes;
	analysis_cache_entries++;
	mutex_unlock(&analysis_cache_lock);
	return;
fail:
	free_analysis_entry(entry);
}
struct rewrite_site {
	unsigned long address;
	u8 length, kind, original[MAX_INSN_SIZE];
};
struct rewrite_records {
	refcount_t refs;
	size_t capacity;
	struct rewrite_site sites[];
};
struct gflux_rewrite_state {
	struct rewrite_records *records;
	/* Per-mm tombstones let committed unmaps discard without allocation or
	 * modifying another mm's immutable records. Append compacts/detaches.
	 */
	unsigned long *live;
	size_t count;
	u64 epoch;
};

static void put_records(struct rewrite_records *records)
{
	if (records && refcount_dec_and_test(&records->refs))
		kvfree(records);
}

/* Caller holds this mm's record mutex. Only successful publication needs
 * writable storage; fork shares the immutable block and copies a bitmap.
 */
static int reserve_records(struct gflux_rewrite_state *state, size_t additional)
{
	struct rewrite_records *records = state->records, *next;
	unsigned long *live;
	size_t count = state->count ? bitmap_weight(state->live, state->count) : 0;
	size_t required, capacity, read, write = 0;

	if (check_add_overflow(count, additional, &required))
		return -ENOMEM;
	if (records && refcount_read(&records->refs) == 1 && required <= records->capacity) {
		if (count == state->count)
			return 0;
		for (read = 0; read < state->count; read++)
			if (test_bit(read, state->live))
				records->sites[write++] = records->sites[read];
		bitmap_zero(state->live, records->capacity);
		bitmap_set(state->live, 0, count);
		state->count = count;
		return 0;
	}
	if (check_mul_overflow(max(required, (size_t)16), (size_t)2, &capacity) ||
	    capacity > UINT_MAX)
		return -ENOMEM;
	next = kvmalloc(struct_size(next, sites, capacity), GFP_KERNEL);
	live = bitmap_zalloc(capacity, GFP_KERNEL);
	if (!next || !live) {
		kvfree(next);
		bitmap_free(live);
		return -ENOMEM;
	}
	refcount_set(&next->refs, 1);
	next->capacity = capacity;
	for (read = 0; read < state->count; read++)
		if (test_bit(read, state->live))
			next->sites[write++] = records->sites[read];
	bitmap_set(live, 0, count);
	put_records(records);
	bitmap_free(state->live);
	state->records = next;
	state->live = live;
	state->count = count;
	return 0;
}

static int reserve_array(void **array, size_t *capacity, size_t count, size_t size)
{
	size_t next, bytes;
	void *replacement;

	if (count <= *capacity)
		return 0;
	if (check_mul_overflow(max(count, (size_t)16), (size_t)2, &next) ||
	    check_mul_overflow(next, size, &bytes))
		return -ENOMEM;
	replacement = gflux_kvrealloc(*array, *capacity * size, bytes, GFP_KERNEL);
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

static int decode_user_insn(struct insn *insn, const u8 *code, size_t length)
{
	int error = insn_decode(insn, code, min_t(size_t, MAX_INSN_SIZE, length), INSN_MODE_64);
	unsigned int i;

	if (error || !insn->vex_prefix.nbytes || insn_vex_m_bits(insn) != 3 ||
	    !gflux_fma4_opcode(insn->opcode.bytes[0]))
		return error;
	/* FMA4 uses VEX3, never EVEX. Scalar forms require L=0; /is4 occupies
	 * a full byte, with the register selector in its high nibble.
	 * W selects which source is memory, not instruction length.
	 * Segment/address-size prefixes are permitted, but legacy mandatory
	 * prefixes, LOCK and a separate REX before VEX are not.
	 */
	if (insn->vex_prefix.nbytes != 3 || insn_vex_p_bits(insn) != INAT_PFX_OPNDSZ ||
	    insn->rex_prefix.nbytes ||
	    (insn->opcode.bytes[0] >= 0x68 && (insn->opcode.bytes[0] & 2) &&
	     X86_VEX_L(insn->vex_prefix.bytes[2])))
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(insn->prefixes.bytes); i++) {
		u8 prefix = insn->prefixes.bytes[i];

		if (prefix == 0x66 || prefix == 0xf2 || prefix == 0xf3 || prefix == 0xf0)
			return -EINVAL;
	}
	return 0;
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

		error = decode_user_insn(&insn, code + offset, length - offset);
		/* ELF executable segments are page-rounded. An odd zero-filled
		 * tail ends in an incomplete ADD encoding; libopcodes prints .byte
		 * there. Accept only all-zero padding, not arbitrary decode failures.
		 */
		if (error == -ENODATA && !memchr_inv(code + offset, 0, length - offset))
			break;
		if (error || !insn.length || insn.emulate_prefix_size) {
			if (current->mm)
				pr_warn_ratelimited("gflux rewrite decode rejected: address=%lx offset=%zu error=%d\n",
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

/* B only retains red-zone patches in regions containing a syscall/gate
 * transform. With neither candidate, instruction decoding cannot contribute
 * any patch. This also permits ordinary instruction fragments at an mprotect
 * boundary in already-patched Flux libraries. This is NOT MPK admission.
 *
 * Search every byte, including immediates (false positives use the decoder).
 * Keep partial candidates at the end on the strict path: do not accidentally
 * accept a split syscall/sigreturn gate by looking only for complete matches.
 */
static bool syscall_rewrite_candidate(const u8 *code, size_t length)
{
	static const u8 call_gate[] = { 0xff, 0x14, 0x25, 0x08, 0, 0x10, 0 };
	size_t i;

	for (i = 0; i < length; i++) {
		if (code[i] == 0x0f && (i + 1 == length || code[i + 1] == 0x05))
			return true;
		if (code[i] == call_gate[0] &&
		    !memcmp(code + i, call_gate, min(sizeof(call_gate), length - i)))
			return true;
	}
	return false;
}

static int analyze_syscalls(const u8 *code, unsigned long address, size_t length,
			    struct rewrite_plan *plan)
{
	return syscall_rewrite_candidate(code, length) ? analyze(code, address, length, plan) : 0;
}

/* Inspect every byte offset, not only decoder boundaries. Ban the WRGSBASE
 * opcode core even without its mandatory F3 prefix: this also covers any
 * ordering of legacy/REX prefixes and gadgets crossing an instruction/page.
 * XRSTOR cannot restore PKRU: R0 keeps XCR0[9] clear and tests this invariant.
 */
#define SENSITIVE_BYTES 3
#define EXEC_EDGE_BYTES (SENSITIVE_BYTES - 1)
#define GFLUX_CPUID_APX_F BIT(21)
#define GFLUX_XCR0_PKRU BIT(9)
static bool sensitive_bytes(const u8 *code)
{
	return code[0] == 0x0f &&
		((code[1] == 0x01 && code[2] == 0xef) ||
		 (code[1] == 0xae && (code[2] & 0xf8) == 0xd8));
}

static bool mov_imm32(const struct insn *insn)
{
	return !insn->prefixes.nbytes && !insn->vex_prefix.nbytes &&
		!X86_REX_W(insn->rex_prefix.value) && insn->opcode.nbytes == 1 &&
		insn->opcode.value >= 0xb8 && insn->opcode.value <= 0xbf &&
		insn->immediate.nbytes == sizeof(u32) &&
		insn->length == 1 + sizeof(u32) + insn->rex_prefix.nbytes;
}

static bool cmp64_rip(const u8 *code, unsigned int length)
{
	return length == 7 && (code[0] & 0xf8) == 0x48 && code[1] == 0x3b &&
		(code[2] & 0xc7) == 0x05;
}

static int trap_instruction(struct rewrite_plan *plan, unsigned long address,
			    size_t offset, unsigned int length, enum patch_kind kind)
{
	u8 replacement[MAX_INSN_SIZE] = { 0x0f, 0x0b };
	size_t i;

	if (length < 2 || length > sizeof(replacement) ||
	    crosses_page(address + offset, length))
		return -ENOEXEC;
	for (i = 0; i < plan->count; i++) {
		const struct rewrite_patch *patch = &plan->patches[i];

		if (offset < patch->offset + patch->length &&
		    patch->offset < offset + length)
			return -ENOEXEC;
	}
	memset(replacement + 2, 0x90, length - 2);
	return push_patch(plan, offset, replacement, length, kind);
}

static int analyze_mpk(const u8 *code, unsigned long address, size_t length,
		       struct rewrite_plan *plan)
{
	size_t offset = 0;

	while (offset < length) {
		struct insn insn;
		enum patch_kind kind;
		size_t i;
		bool found = false;
		int error = decode_user_insn(&insn, code + offset, length - offset);

		if (error == -ENODATA && !memchr_inv(code + offset, 0, length - offset))
			break;
		if (error || !insn.length || insn.emulate_prefix_size)
			return -ENOEXEC;
		for (i = offset; i < offset + insn.length && length - i >= SENSITIVE_BYTES; i++) {
			if (!sensitive_bytes(code + i))
				continue;
			/* Do not silently change a second instruction across a boundary. */
			if (i + SENSITIVE_BYTES > offset + insn.length)
				return -ENOEXEC;
			found = true;
		}
		if (found) {
			if (mov_imm32(&insn))
				kind = PATCH_MOV_IMM32;
			else if (cmp64_rip(code + offset, insn.length))
				kind = PATCH_CMP64_RIP;
			else if (insn.opcode.nbytes == 2 && insn.opcode.bytes[0] == 0x0f &&
				 ((insn.opcode.bytes[1] == 0x01 && insn.modrm.value == 0xef) ||
				  (insn.opcode.bytes[1] == 0xae && (insn.modrm.value & 0xf8) == 0xd8)))
				kind = PATCH_FORBIDDEN;
			else
				return -ENOEXEC;
			error = trap_instruction(plan, address, offset, insn.length, kind);
			if (error)
				return error;
		}
		offset += insn.length;
	}
	return 0;
}

static int patch_order(const void *first, const void *second)
{
	const struct rewrite_patch *a = first, *b = second;

	return (a->offset > b->offset) - (a->offset < b->offset);
}

static bool scan_byte(u8 window[SENSITIVE_BYTES], u8 byte)
{
	/* Fixed three-byte window. With -fno-builtin, a two-byte memmove is
	 * otherwise a real out-of-line call for every input byte.
	 */
	BUILD_BUG_ON(SENSITIVE_BYTES != 3 || EXEC_EDGE_BYTES != 2);
	window[0] = window[1];
	window[1] = window[2];
	window[EXEC_EDGE_BYTES] = byte;
	return sensitive_bytes(window);
}

bool gflux_exec_bytes_safe(const u8 *code, size_t length)
{
	u8 window[SENSITIVE_BYTES] = { };
	size_t i;

	for (i = 0; i < length; i++)
		if (scan_byte(window, code[i]))
			return false;
	return true;
}

static int analyze_mpk_if_needed(const u8 *code, unsigned long address, size_t length,
				 struct rewrite_plan *plan)
{
	return gflux_exec_bytes_safe(code, length) ? 0 : analyze_mpk(code, address, length, plan);
}

/* Validate the final patched stream, including both executable neighbors.
 * Never trust a valid original stream to imply a valid patched stream.
 */
static int scan_plan(const u8 *code, size_t length, struct rewrite_plan *plan,
		     const u8 *before, size_t before_length,
		     const u8 *after, size_t after_length)
{
	u8 window[SENSITIVE_BYTES] = { };
	size_t offset, patch = 0;

	if (before_length > EXEC_EDGE_BYTES || after_length > EXEC_EDGE_BYTES)
		return -EINVAL;
	sort(plan->patches, plan->count, sizeof(*plan->patches), patch_order, NULL);
	for (offset = 0; offset < plan->count; offset++) {
		const struct rewrite_patch *entry = &plan->patches[offset];

		if (!entry->length || entry->offset > length || entry->length > length - entry->offset ||
		    (offset && plan->patches[offset - 1].offset +
		     plan->patches[offset - 1].length > entry->offset))
			return -ENOEXEC;
	}
	for (offset = 0; offset < before_length; offset++)
		scan_byte(window, before[offset]);
	for (offset = 0; offset < length; offset++) {
		u8 byte = code[offset];

		while (patch < plan->count && offset >= plan->patches[patch].offset + plan->patches[patch].length)
			patch++;
		if (patch < plan->count && offset >= plan->patches[patch].offset)
			byte = plan->patches[patch].bytes[offset - plan->patches[patch].offset];
		if (scan_byte(window, byte))
			return -ENOEXEC;
	}
	for (offset = 0; offset < after_length; offset++)
		if (scan_byte(window, after[offset]))
			return -ENOEXEC;
	return 0;
}

/* Read the Linux page, not a possibly revoked hardware projection of its
 * user VA. The caller holds mmap_lock and restricts this to executable VMAs.
 * No fault, application access, or record lock is involved in this snapshot.
 */
static bool read_code_page(struct vm_area_struct *vma, unsigned long address,
			   u8 *bytes, size_t length)
{
	struct page *page;

	if (address < vma->vm_start || address >= vma->vm_end || length > vma->vm_end - address ||
	    offset_in_page(address) + length > PAGE_SIZE)
		return false;
	page = gflux_follow_code_page(vma, address);
	if (IS_ERR_OR_NULL(page))
		return gflux_exec_image_read(vma, address, bytes, length);
	memcpy(bytes, page_address(page) + offset_in_page(address), length);
	put_page(page);
	return true;
}

static int executable_edge(unsigned long address, u8 *bytes, size_t *length)
{
	struct vm_area_struct *vma;
	int error = 0;

	*length = 0;
	mmap_read_lock(current->mm);
	vma = find_vma(current->mm, address);
	if (vma && address >= vma->vm_start && (vma->vm_flags & VM_EXEC) &&
	    !gflux_xol_required(vma->vm_flags)) {
		if (!read_code_page(vma, address, bytes, EXEC_EDGE_BYTES))
			error = -EFAULT;
		else
			*length = EXEC_EDGE_BYTES;
	}
	mmap_read_unlock(current->mm);
	return error;
}

#ifdef CONFIG_GFLUX_MPK
struct mpk_gate {
	unsigned long address, pkru;
};
extern const struct mpk_gate __gflux_mpk_gates[], __gflux_mpk_gates_end[];
extern const char __gflux_mpk_bad_pkru[];

static bool checked_gate(const u8 *code, size_t remaining)
{
	const struct mpk_gate *gate;
	unsigned long target;
	s32 displacement;

	if (remaining < 12 || code[3] != 0x83 || code[4] != 0xf8)
		return false;
	if (code[6] == 0x75) {
		target = (unsigned long)code + 8 + (s8)code[7];
	} else if (code[6] == 0x0f && code[7] == 0x85) {
		memcpy(&displacement, code + 8, sizeof(displacement));
		target = (unsigned long)code + 12 + displacement;
	} else {
		return false;
	}
	if (target != (unsigned long)__gflux_mpk_bad_pkru)
		return false;
	for (gate = __gflux_mpk_gates; gate < __gflux_mpk_gates_end; gate++)
		if (gate->address == (unsigned long)code && code[5] == (u8)gate->pkru &&
		    (gate->pkru == GFLUX_MPK_KERNEL_PKRU || gate->pkru == GFLUX_MPK_APP_PKRU))
			return true;
	return false;
}

static bool image_sensitive_bytes(const u8 *code, size_t offset)
{
	insn_attr_t previous;

	if (!sensitive_bytes(code + offset))
		return false;
	if (code[offset + 1] != 0xae || !offset)
		return true;
	/* WRGSBASE needs F3, optionally followed by other legacy/REX prefixes.
	 * A preceding non-prefix terminates every possible prefix chain. This
	 * matters for 0f ae d8..df inside call displacements in immutable text.
	 * Keep unknown section edges and all possible prefix chains conservative;
	 * WRPKRU and the mutable App/JIT/page-edge policy remain unchanged.
	 */
	previous = inat_get_opcode_attribute(code[offset - 1]);
	return inat_is_legacy_prefix(previous) || inat_is_rex_prefix(previous);
}

/* Match both alignments of the 0f 01 / 0f ae opcode prefixes. Subtraction
 * may mark extra lanes after a match; the full byte predicate rejects those.
 * Every candidate retains the existing preceding-prefix and gate checks.
 */
static __always_inline u64 image_opcode_pairs(u64 word)
{
	u64 wrpkru = word ^ 0x010f010f010f010fULL;
	u64 wrgsbase = word ^ 0xae0fae0fae0fae0fULL;
	const u64 ones = 0x0001000100010001ULL;
	const u64 high = 0x8000800080008000ULL;

	return ((wrpkru - ones) & ~wrpkru & high) |
	       ((wrgsbase - ones) & ~wrgsbase & high);
}

static size_t __init next_image_sensitive(const u8 *code, size_t length, size_t offset)
{
	/* Eight candidate starts need ten bytes, including the final third byte.
	 * Unaligned loads and the byte tail never extend beyond the section.
	 */
	while (length - offset >= sizeof(u64) + SENSITIVE_BYTES - 1) {
		u64 even = image_opcode_pairs(get_unaligned_le64(code + offset));
		u64 odd = image_opcode_pairs(get_unaligned_le64(code + offset + 1));
		u64 matches = (even >> 8) | odd;

		if (!matches) {
			offset += sizeof(u64);
			continue;
		}
		offset += __ffs64(matches) >> 3;
		if (sensitive_bytes(code + offset))
			return offset;
		offset++;
	}
	while (length - offset >= SENSITIVE_BYTES) {
		if (sensitive_bytes(code + offset))
			return offset;
		offset++;
	}
	return length;
}

static int __init scan_image_text(const char *begin, const char *end)
{
	const u8 *code = (const u8 *)begin;
	size_t length = end - begin, offset;
	int gates = 0;

	for (offset = next_image_sensitive(code, length, 0);
	     offset + SENSITIVE_BYTES <= length;
	     offset = next_image_sensitive(code, length, offset + 1)) {
		if (!image_sensitive_bytes(code, offset))
			continue;
		if (code[offset + 1] != 0x01 || !checked_gate(code + offset, length - offset)) {
			pr_err("gflux rejects unsafe image instruction at %px\n", code + offset);
			return -ENOEXEC;
		}
		gates++;
	}
	return gates;
}
#endif

int __init gflux_rewrite_init(void)
{
#ifdef CONFIG_GFLUX_MPK
	u32 eax, ebx, ecx, edx, xcr0;
	int text, init;

	/* This decoder/policy covers legacy, REX and VEX/EVEX encodings, not
	 * APX REX2. Do not silently admit an ISA with alternate opcode maps.
	 */
	cpuid_count(7, 1, &eax, &ebx, &ecx, &edx);
	if (edx & GFLUX_CPUID_APX_F) {
		pr_err("gflux MPK admission does not support APX/REX2\n");
		return -EOPNOTSUPP;
	}
	asm volatile("xgetbv" : "=a"(xcr0), "=d"(edx) : "c"(0));
	if (xcr0 & GFLUX_XCR0_PKRU) {
		pr_err("gflux MPK admission requires XCR0.PKRU disabled\n");
		return -EPERM;
	}
	if (gflux_seed_admission(&text)) {
		if (text != __gflux_mpk_gates_end - __gflux_mpk_gates)
			return -ENOEXEC;
		pr_info("gflux MPK seed admission reused: gates=%d\n", text);
		return 0;
	}
	text = scan_image_text(_stext, _etext);
	init = scan_image_text(_sinittext, _einittext);

	if (text < 0 || init < 0 || text + init != __gflux_mpk_gates_end - __gflux_mpk_gates) {
		gflux_seed_publish_admission(-1);
		return -ENOEXEC;
	}
	gflux_seed_publish_admission(text + init);
	pr_info("gflux MPK image admission passed: gates=%d\n", text + init);
#endif
	return 0;
}

static u64 *register_address(struct pt_regs *regs, unsigned int reg)
{
	static const unsigned int offsets[] = {
		offsetof(struct pt_regs, ax), offsetof(struct pt_regs, cx),
		offsetof(struct pt_regs, dx), offsetof(struct pt_regs, bx),
		offsetof(struct pt_regs, sp), offsetof(struct pt_regs, bp),
		offsetof(struct pt_regs, si), offsetof(struct pt_regs, di),
		offsetof(struct pt_regs, r8), offsetof(struct pt_regs, r9),
		offsetof(struct pt_regs, r10), offsetof(struct pt_regs, r11),
		offsetof(struct pt_regs, r12), offsetof(struct pt_regs, r13),
		offsetof(struct pt_regs, r14), offsetof(struct pt_regs, r15),
	};

	return (u64 *)((char *)regs + offsets[reg]);
}

/* Snapshot records, never keep pointers into them across a fault/schedule.
 * Executable bytes may be retired by munmap while a residual is being read.
 */
/* Success retains mmap_lock and the record mutex until register commit. */
static bool lock_residual(const struct rewrite_site *site, u64 epoch)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	u8 bytes[MAX_INSN_SIZE];
	bool match = false;
	unsigned int i;

	mmap_read_lock(mm);
	vma = find_vma(mm, site->address);
	if (!vma || site->address < vma->vm_start ||
	    site->length > vma->vm_end - site->address ||
	    !(vma->vm_flags & VM_EXEC) || (vma->vm_flags & VM_WRITE) ||
	    !read_code_page(vma, site->address, bytes, site->length))
		goto out;
	if (bytes[0] != 0x0f || bytes[1] != 0x0b)
		goto out;
	for (i = 2; i < site->length; i++)
		if (bytes[i] != 0x90)
			goto out;
	mutex_lock(&mm->context.rewrite_state_mutex);
	match = mm->context.rewrite_state && mm->context.rewrite_state->epoch == epoch;
	if (match)
		return true;
	mutex_unlock(&mm->context.rewrite_state_mutex);
out:
	mmap_read_unlock(mm);
	return match;
}

static void unlock_residual(void)
{
	mutex_unlock(&current->mm->context.rewrite_state_mutex);
	mmap_read_unlock(current->mm);
}

bool gflux_rewrite_exception(struct pt_regs *regs)
{
	struct mm_struct *mm = current->mm;
	struct gflux_rewrite_state *state;
	struct rewrite_site site = { };
	unsigned long rhs, flags, address;
	u64 epoch = 0;
	size_t i;
	u32 immediate;
	s32 displacement;
	unsigned int reg, opcode;

	mutex_lock(&mm->context.rewrite_state_mutex);
	state = mm->context.rewrite_state;
	if (state) {
		epoch = state->epoch;
		for (i = 0; i < state->count; i++)
			if (test_bit(i, state->live) && state->records->sites[i].address == regs->ip) {
				site = state->records->sites[i];
				break;
			}
	}
	mutex_unlock(&mm->context.rewrite_state_mutex);
	if ((site.kind != PATCH_MOV_IMM32 && site.kind != PATCH_CMP64_RIP) ||
	    !lock_residual(&site, epoch))
		return false;
	if (site.kind == PATCH_MOV_IMM32) {
		opcode = site.length == 6 ? 1 : 0;
		reg = (site.original[opcode] - 0xb8) |
			(opcode ? X86_REX_B(site.original[0]) << 3 : 0);
		memcpy(&immediate, site.original + opcode + 1, sizeof(immediate));
		*register_address(regs, reg) = immediate;
	} else {
		/* Never hold the record or mmap locks across a sleepable data read. */
		unlock_residual();
		reg = ((site.original[2] >> 3) & 7) | ((site.original[0] & 4) << 1);
		memcpy(&displacement, site.original + 3, sizeof(displacement));
		address = regs->ip + site.length + displacement;
		/* This is an application data access, not a privileged kernel read. */
		if (get_user(rhs, (unsigned long __user *)address)) {
			current->thread.trap_nr = GFLUX_TRAP_PF;
			current->thread.error_code = GFLUX_PF_USER;
			current->thread.cr2 = address;
			force_sig_fault(SIGSEGV, SEGV_MAPERR, (void __user *)address);
			return true;
		}
		if (!lock_residual(&site, epoch))
			return false;
		asm volatile("cmpq %2, %1; pushfq; popq %0" : "=r"(flags) :
			     "r"(*register_address(regs, reg)), "r"(rhs) : "cc", "memory");
#define CMP_FLAGS (X86_EFLAGS_CF | X86_EFLAGS_PF | X86_EFLAGS_AF | \
		   X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_OF)
		regs->flags = (regs->flags & ~CMP_FLAGS) | (flags & CMP_FLAGS);
#undef CMP_FLAGS
	}
	regs->ip += site.length;
	unlock_residual();
	if (regs->flags & X86_EFLAGS_TF)
		force_sig_fault(SIGTRAP, TRAP_TRACE, (void __user *)regs->ip);
	return true;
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
void gflux_discard_exec(struct mm_struct *mm, unsigned long start, unsigned long end)
{
	struct gflux_rewrite_state *state;
	size_t read;

	mutex_lock(&mm->context.rewrite_state_mutex);
	state = mm->context.rewrite_state;
	if (state) {
		state->epoch++;
		for (read = 0; read < state->count; read++) {
			struct rewrite_site *site = &state->records->sites[read];

			if (site->address < end && site->address + site->length > start)
				__clear_bit(read, state->live);
		}
	}
	mutex_unlock(&mm->context.rewrite_state_mutex);
}

int gflux_invalidate_exec(void *address, unsigned long length, bool restore)
{
	struct gflux_rewrite_state *state;
	struct rewrite_site *snapshot = NULL;
	unsigned long start = (unsigned long)address, end;
	size_t read, count = 0;
	int error = 0;

	if (!length)
		return 0;
	if (!current->mm || check_add_overflow(start, length, &end))
		return -EINVAL;
	lockdep_assert_held(&current->mm->context.rewrite_mutex);
	if (!restore) {
		gflux_discard_exec(current->mm, start, end);
		return 0;
	}
	mutex_lock(&current->mm->context.rewrite_state_mutex);
	state = current->mm->context.rewrite_state;
	if (state && state->count) {
		snapshot = kvmalloc_array(state->count, sizeof(*snapshot), GFP_KERNEL);
		if (!snapshot)
			error = -ENOMEM;
		else
			for (read = 0; read < state->count; read++)
				if (test_bit(read, state->live) &&
				    contains(start, end, &state->records->sites[read]))
					snapshot[count++] = state->records->sites[read];
	}
	mutex_unlock(&current->mm->context.rewrite_state_mutex);
	if (error)
		return error;
	/* No record lock spans a user access: copy_to_user can fault and sleep.
	 * The owning mm transaction mutex also excludes fork's metadata snapshot.
	 */
	for (read = 0; read < count; read++) {
		struct rewrite_site *site = &snapshot[read];

		if (gflux_rewrite_copy_to_user((void __user *)site->address,
						   site->original, site->length)) {
			error = -EFAULT;
			break;
		}
	}
	if (!error)
		gflux_discard_exec(current->mm, start, end);
	kvfree(snapshot);
	return error;
}

static void free_rewrite_state(struct gflux_rewrite_state *state);

/* A failed linear disassembly is not a proof that an ELF text segment is
 * invalid: assembly libraries embed lookup tables among instructions. Keep
 * that range's original bytes and native syscall ABI, with no partial B
 * patches. Flux's CALL-based sigreturn gate cannot use this fallback.
 */
static bool has_flux_sigreturn_gate(const u8 *code, size_t length)
{
	static const u8 gate[] = { 0xff, 0x14, 0x25, 0x08, 0, 0x10, 0 };
	size_t i;

	for (i = 0; i < length; i++)
		if (code[i] == gate[0] &&
		    !memcmp(code + i, gate, min(sizeof(gate), length - i)))
			return true;
	return false;
}

static int native_exec_policy(const u8 *code, size_t length,
		const u8 *before, size_t before_length, const u8 *after, size_t after_length,
		struct gflux_exec_policy *policy)
{
	u8 window[SENSITIVE_BYTES] = { };
	unsigned long *xol;
	size_t i, page, first, last, pages = length >> PAGE_SHIFT;

	if (!policy || !length || !PAGE_ALIGNED(policy->start) || !PAGE_ALIGNED(length) ||
	    pages > UINT_MAX || before_length > EXEC_EDGE_BYTES || after_length > EXEC_EDGE_BYTES)
		return -ENOEXEC;
	xol = bitmap_zalloc(pages, GFP_KERNEL);
	if (!xol)
		return -ENOMEM;
	for (i = 0; i < before_length; i++)
		scan_byte(window, before[i]);
	for (i = 0; i < length + after_length; i++) {
		if (!scan_byte(window, i < length ? code[i] : after[i - length]))
			continue;
		/* Every page overlapping the sensitive core stays NX. For an edge
		 * crossing, the owned edge page suffices; never change a neighbor's
		 * permissions or data. Instruction fetch then enters checked XOL.
		 */
		first = i > EXEC_EDGE_BYTES ? i - EXEC_EDGE_BYTES : 0;
		last = min(i, length - 1);
		for (page = first >> PAGE_SHIFT; page <= last >> PAGE_SHIFT; page++)
			__set_bit(page, xol);
	}
	if (bitmap_empty(xol, pages)) {
		bitmap_free(xol);
		xol = NULL;
	}
	policy->xol = xol;
	if (IS_ENABLED(CONFIG_GFLUX_SELFTEST))
		pr_info_ratelimited("gflux native execution fallback: pages=%zu xol_pages=%u\n",
			pages, xol ? bitmap_weight(xol, pages) : 0);
	return 0;
}

static int analyze_local_execution(const u8 *code, unsigned long address,
				   unsigned long length, struct rewrite_plan *plan)
{
	int error = IS_ENABLED(CONFIG_GFLUX_NATIVE_SYSCALLS) ? 0 :
		analyze_syscalls(code, address, length, plan);

	if (!error && IS_ENABLED(CONFIG_GFLUX_MPK))
		error = analyze_mpk_if_needed(code, address, length, plan);
	return error;
}

static int analyze_execution(const u8 *code, unsigned long address,
			    unsigned long length, struct rewrite_plan *plan,
			    struct gflux_exec_policy *policy, bool image_builder)
{
	u8 before[EXEC_EDGE_BYTES], after[EXEC_EDGE_BYTES];
	size_t before_length = 0, after_length = 0;
	bool cacheable = image_builder && PAGE_ALIGNED(address) &&
		PAGE_ALIGNED(length) && length && length <= ANALYSIS_CACHE_BYTES;
	int error;

	if (!cacheable || !copy_cached_analysis(code, length, plan, &error)) {
		error = analyze_local_execution(code, address, length, plan);
		if (cacheable)
			cache_analysis(code, length, plan, error);
	}

	if (IS_ENABLED(CONFIG_GFLUX_MPK)) {
		int edge_error;

		if (error && error != -ENOEXEC)
			return error;
		edge_error = address >= EXEC_EDGE_BYTES ?
			executable_edge(address - EXEC_EDGE_BYTES, before, &before_length) : 0;
		if (!edge_error)
			edge_error = executable_edge(address + length, after, &after_length);
		if (edge_error)
			return edge_error;
		if (error == -ENOEXEC && policy && !has_flux_sigreturn_gate(code, length)) {
			error = native_exec_policy(code, length, before, before_length, after, after_length, policy);
			if (!error)
				plan->count = 0; /* Discard ALL uncommitted B/MPK transformations. */
			return error;
		}
		if (!error)
			error = scan_plan(code, length, plan, before, before_length, after, after_length);
	}
	return error;
}

/* Caller owns state exclusively or holds its mm's record mutex. */
static int record_plan(struct gflux_rewrite_state *state, const u8 *code,
		       unsigned long address, const struct rewrite_plan *plan)
{
	size_t i;
	int error = reserve_records(state, plan->count);

	if (error)
		return error;
	for (i = 0; i < plan->count; i++) {
		const struct rewrite_patch *patch = &plan->patches[i];
		struct rewrite_site *site = &state->records->sites[state->count];

		__set_bit(state->count++, state->live);
		site->address = address + patch->offset;
		site->length = patch->length;
		site->kind = patch->kind;
		memcpy(site->original, code + patch->offset, patch->length);
	}
	return 0;
}

/* No application alias points at this buffer. Record capacity is reserved
 * before the caller's fallible VMA replacement; finish publishes without
 * allocating, under the same rewrite transaction and mmap write lock.
 */
int gflux_rewrite_image_prepare(u8 *code, unsigned long address, unsigned long length,
				struct gflux_rewrite_state **prepared, struct gflux_exec_policy *policy)
{
	struct mm_struct *mm = current->mm;
	struct gflux_rewrite_state *state = NULL, *target;
	struct rewrite_plan plan = { };
	unsigned long end;
	size_t i;
	int error;

	*prepared = NULL;
	if (!code || !mm || !policy || !length || check_add_overflow(address, length, &end))
		return -EINVAL;
	lockdep_assert_held(&mm->context.rewrite_mutex);
	policy->start = address;
	policy->end = end;
	error = analyze_execution(code, address, length, &plan, policy, true);
	if (error || !plan.count)
		goto out;
	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (!state) {
		error = -ENOMEM;
		goto out;
	}
	error = record_plan(state, code, address, &plan);
	if (error)
		goto out;
	for (i = 0; i < plan.count; i++)
		memcpy(code + plan.patches[i].offset, plan.patches[i].bytes, plan.patches[i].length);
	mutex_lock(&mm->context.rewrite_state_mutex);
	target = mm->context.rewrite_state;
	if (!target) {
		target = kzalloc(sizeof(*target), GFP_KERNEL);
		mm->context.rewrite_state = target;
	}
	error = target ? reserve_records(target, state->count) : -ENOMEM;
	mutex_unlock(&mm->context.rewrite_state_mutex);
out:
	kvfree(plan.patches);
	if (error)
		free_rewrite_state(state);
	else
		*prepared = state;
	return error;
}

void gflux_rewrite_image_finish(struct mm_struct *mm,
			       struct gflux_rewrite_state *prepared, bool publish)
{
	struct gflux_rewrite_state *target;

	if (!prepared)
		return;
	lockdep_assert_held(&mm->context.rewrite_mutex);
	if (publish) {
		mmap_assert_write_locked(mm);
		mutex_lock(&mm->context.rewrite_state_mutex);
		target = mm->context.rewrite_state;
		BUG_ON(!target || !target->records ||
		       refcount_read(&target->records->refs) != 1 ||
		       prepared->count > target->records->capacity - target->count);
		memcpy(target->records->sites + target->count, prepared->records->sites,
		       prepared->count * sizeof(struct rewrite_site));
		bitmap_set(target->live, target->count, prepared->count);
		target->count += prepared->count;
		mutex_unlock(&mm->context.rewrite_state_mutex);
	}
	free_rewrite_state(prepared);
}

int gflux_rewrite_exec(void *address, unsigned long length, struct gflux_exec_policy *policy)
{
	extern const char gflux_vdso_start[], gflux_vdso_end[];
	struct gflux_rewrite_state *state;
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
		return !IS_ENABLED(CONFIG_GFLUX_MPK) || gflux_exec_bytes_safe(address, length) ?
			0 : -ENOEXEC;
	if (!length)
		return 0;
	if (!current->mm || !address || check_add_overflow((unsigned long)address, length, &end))
		return -EINVAL;
	lockdep_assert_held(&current->mm->context.rewrite_mutex);
	if (policy) {
		policy->start = (unsigned long)address;
		policy->end = end;
	}
	error = gflux_invalidate_exec(address, length, true);
	if (error)
		return error;
	mutex_lock(&current->mm->context.rewrite_state_mutex);
	state = current->mm->context.rewrite_state;
	if (!state) {
		state = kzalloc(sizeof(*state), GFP_KERNEL);
		current->mm->context.rewrite_state = state;
	}
	epoch = state ? state->epoch : 0;
	mutex_unlock(&current->mm->context.rewrite_state_mutex);
	if (!state)
		return -ENOMEM;
	code = kvmalloc(length, GFP_KERNEL);
	if (!code)
		return -ENOMEM;
	if (gflux_rewrite_copy_from_user(code, (const void __user *)address, length)) {
		error = -EFAULT;
		goto out;
	}
	error = analyze_execution(code, (unsigned long)address, length, &plan, policy, false);
	if (error || !plan.count)
		goto out;
	mutex_lock(&current->mm->context.rewrite_state_mutex);
	if (epoch != state->epoch) {
		error = -EAGAIN;
		goto unlock;
	}
	error = record_plan(state, code, (unsigned long)address, &plan);
unlock:
	mutex_unlock(&current->mm->context.rewrite_state_mutex);
	if (error)
		goto out;
	for (i = 0; i < plan.count; i++) {
		const struct rewrite_patch *patch = &plan.patches[i];

		if (gflux_rewrite_copy_to_user((u8 __user *)address + patch->offset,
						   patch->bytes, patch->length)) {
			error = -EFAULT;
			/* Failure leaves the caller's range NX, even if rollback faults. */
			gflux_invalidate_exec(address, length, true);
			break;
		}
	}
	mutex_lock(&current->mm->context.rewrite_state_mutex);
	if (epoch != state->epoch && !error)
		error = -EAGAIN;
	mutex_unlock(&current->mm->context.rewrite_state_mutex);
out:
	kvfree(plan.patches);
	kvfree(code);
	return error;
}

static void free_rewrite_state(struct gflux_rewrite_state *state)
{
	if (state) {
		put_records(state->records);
		bitmap_free(state->live);
		kfree(state);
	}
}

static int copy_rewrite_state(struct gflux_rewrite_state *old,
			      struct gflux_rewrite_state **result)
{
	struct gflux_rewrite_state *state;

	*result = NULL;
	if (!old || !old->count || bitmap_empty(old->live, old->count))
		return 0;
	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (!state)
		return -ENOMEM;
	state->epoch = old->epoch;
	state->live = bitmap_zalloc(old->records->capacity, GFP_KERNEL);
	if (!state->live) {
		kfree(state);
		return -ENOMEM;
	}
	bitmap_copy(state->live, old->live, old->count);
	refcount_inc(&old->records->refs);
	state->records = old->records;
	state->count = old->count;
	*result = state;
	return 0;
}

int gflux_rewrite_clone(struct mm_struct *oldmm, struct mm_struct *mm)
{
	u64 stamp = gflux_mm_probe_begin();
	int error;

	lockdep_assert_held(&oldmm->context.rewrite_mutex);
	mmap_assert_write_locked(oldmm);
	error = copy_rewrite_state(oldmm->context.rewrite_state, &mm->context.rewrite_state);
	gflux_mm_probe_end(GFLUX_MM_FORK_REWRITE, stamp);
	return error;
}

void gflux_rewrite_destroy(struct mm_struct *mm)
{
	struct gflux_rewrite_state *state = mm->context.rewrite_state;

	mm->context.rewrite_state = NULL;
	free_rewrite_state(state);
}

#ifdef CONFIG_GFLUX_SELFTEST
#include "tests/libos/rewrite.c"

#endif
