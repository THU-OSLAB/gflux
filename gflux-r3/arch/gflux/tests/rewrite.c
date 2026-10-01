// SPDX-License-Identifier: GPL-2.0
/* Included only in the tested translation unit: no production test exports. */
static void __init check_mpk_plan(void)
{
	static const u8 wrpkru[] = { 0x0f, 0x01, 0xef, 0xc3 };
	static const u8 wrgsbase[] = { 0xf3, 0x48, 0x0f, 0xae, 0xd8, 0xc3 };
	static const u8 mov[] = { 0xb8, 0x0f, 0x01, 0xef, 0x12, 0xc3 };
	static const u8 mov_ext[] = { 0x41, 0xb8, 0x0f, 0x01, 0xef, 0x12, 0xc3 };
	static const u8 cmp[] = { 0x48, 0x3b, 0x3d, 0x0f, 0x01, 0xef, 0, 0xc3 };
	static const u8 head[] = { 0xef, 0xc3 }, tail[] = { 0x0f, 0x01 };
	static const u8 gs_head[] = { 0xd8, 0xc3 }, gs_tail[] = { 0x0f, 0xae };
	static const u8 clean[] = { 0x90, 0x90, 0x90, 0xc3 };
	static const struct {
		const u8 *bytes;
		size_t length;
		enum patch_kind kind;
	} cases[] = {
		{ wrpkru, sizeof(wrpkru), PATCH_FORBIDDEN },
		{ wrgsbase, sizeof(wrgsbase), PATCH_FORBIDDEN },
		{ mov, sizeof(mov), PATCH_MOV_IMM32 },
		{ mov_ext, sizeof(mov_ext), PATCH_MOV_IMM32 },
		{ cmp, sizeof(cmp), PATCH_CMP64_RIP },
	};
	struct rewrite_plan plan = { };
	size_t i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		BUG_ON(analyze_mpk_if_needed(cases[i].bytes, PAGE_SIZE, cases[i].length, &plan));
		BUG_ON(plan.count != 1 || plan.patches[0].kind != cases[i].kind);
		BUG_ON(scan_plan(cases[i].bytes, cases[i].length, &plan, NULL, 0, NULL, 0));
		plan.count = 0;
	}
	/* Skipping MPK decoding of safe original bytes never certifies bytes
	 * introduced by another transform: the final overlay scan must reject.
	 */
	BUG_ON(analyze_mpk_if_needed(clean, PAGE_SIZE, sizeof(clean), &plan) || plan.count);
	BUG_ON(push_patch(&plan, 0, wrpkru, 3, PATCH_REDZONE));
	BUG_ON(scan_plan(clean, sizeof(clean), &plan, NULL, 0, NULL, 0) != -ENOEXEC);
	plan.count = 0;
	BUG_ON(scan_plan(head, sizeof(head), &plan, tail, sizeof(tail), NULL, 0) != -ENOEXEC);
	BUG_ON(scan_plan(tail, sizeof(tail), &plan, NULL, 0, head, 1) != -ENOEXEC);
	BUG_ON(scan_plan(gs_head, sizeof(gs_head), &plan, gs_tail, sizeof(gs_tail), NULL, 0) != -ENOEXEC);
	BUG_ON(analyze_mpk_if_needed(wrpkru, PAGE_SIZE - 1, sizeof(wrpkru), &plan) != -ENOEXEC);
	kvfree(plan.patches);
}

static void __init check_plan(const u8 *input, size_t length, unsigned long address,
			      const u8 *expected, int error)
{
	struct rewrite_plan plan = { };
	u8 output[64];
	size_t i;

	BUG_ON(length > sizeof(output));
	BUG_ON(analyze_syscalls(input, address, length, &plan) != error);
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

static void __init check_fma4_decode(void)
{
	static const u8 groups[] = { 0x5c, 0x68, 0x6c, 0x78, 0x7c };
	static const u8 memory[] = { 0xc4, 0xe3, 0x79, 0x6b, 0x44, 0x24, 0xf8, 0x10 };
	static const u8 redzone[] = { 0xc4, 0xe3, 0x79, 0x6b, 0x44, 0x24, 0xf8, 0x10,
				    0x0f, 0x05, 0xc3 };
	static const u8 rewritten[] = { 0xc4, 0xe3, 0x79, 0x6b, 0x44, 0x24, 0xf0, 0x10,
				      0xff, 0xd0, 0xc3 };
	static const u8 riprel[] = { 0xc4, 0xe3, 0xf9, 0x6b, 0x05, 1, 2, 3, 4, 0x20 };
	static const u8 addr32[] = { 0x67, 0xc4, 0xe3, 0x79, 0x6b, 0x44, 0x24, 0xf8, 0x10 };
	static const u8 hidden_wrpkru[] = { 0xc4, 0xe3, 0x79, 0x6b, 0x84, 0x24,
					  0x0f, 0x01, 0xef, 0, 0x10, 0xc3 };
	static const u8 evex[] = { 0x62, 0xf3, 0x7d, 0x08, 0x6b, 0xc2, 0x10 };
	u8 code[] = { 0xc4, 0xe3, 0xf9, 0x6b, 0xc2, 0x10 };
	u8 prefixed[sizeof(code) + 1];
	struct rewrite_plan plan = { };
	struct insn insn;
	unsigned int group, member, w, l, size, valid = 0;

	/* Decode bytes only: Intel need not advertise or execute FMA4. */
	for (group = 0; group < ARRAY_SIZE(groups); group++)
		for (member = 0; member < 4; member++)
			for (w = 0; w < 2; w++)
				for (l = 0; l < 2; l++) {
					bool scalar = groups[group] >= 0x68 && (member & 2);

					code[2] = 0x79 | (w << 7) | (l << 2);
					code[3] = groups[group] + member;
					if (scalar && l) {
						BUG_ON(!decode_user_insn(&insn, code, sizeof(code)));
						continue;
					}
					BUG_ON(decode_user_insn(&insn, code, sizeof(code)));
					BUG_ON(insn.length != sizeof(code) || insn.modrm.nbytes != 1 ||
					       insn.immediate.nbytes != 1 || insn.immediate.value != 0x10);
					for (size = 0; size < sizeof(code); size++)
						BUG_ON(!decode_user_insn(&insn, code, size));
					BUG_ON(analyze_mpk(code, PAGE_SIZE, sizeof(code), &plan));
					BUG_ON(plan.count);
					valid++;
				}
	BUG_ON(valid != 64);
	for (size = 0; size < sizeof(memory); size++)
		BUG_ON(!decode_user_insn(&insn, memory, size));
	BUG_ON(decode_user_insn(&insn, memory, sizeof(memory)));
	BUG_ON(insn.length != sizeof(memory) || insn.sib.value != 0x24 ||
	       insn.displacement.value != -8 || insn_offset_displacement(&insn) != 6);
	BUG_ON(decode_user_insn(&insn, riprel, sizeof(riprel)));
	BUG_ON(insn.length != sizeof(riprel) || insn.displacement.nbytes != 4);
	BUG_ON(decode_user_insn(&insn, addr32, sizeof(addr32)));
	BUG_ON(insn.length != sizeof(addr32) || insn.addr_bytes != 4);
	code[2] = 0x79;
	code[3] = 0x6b;
	for (member = 0; member < 4; member++) {
		if (member == INAT_PFX_OPNDSZ)
			continue;
		code[2] = 0x78 | member;
		BUG_ON(!decode_user_insn(&insn, code, sizeof(code)));
	}
	code[2] = 0x79;
	memcpy(prefixed + 1, code, sizeof(code));
	prefixed[0] = 0xf0;
	BUG_ON(!decode_user_insn(&insn, prefixed, sizeof(prefixed)));
	prefixed[0] = 0x48;
	BUG_ON(!decode_user_insn(&insn, prefixed, sizeof(prefixed)));
	BUG_ON(!decode_user_insn(&insn, evex, sizeof(evex)));
	check_plan(redzone, sizeof(redzone), PAGE_SIZE, rewritten, 0);
	check_plan(memory, sizeof(memory), PAGE_SIZE, memory, 0);
	BUG_ON(analyze_mpk(hidden_wrpkru, PAGE_SIZE, sizeof(hidden_wrpkru), &plan) != -ENOEXEC);
	kvfree(plan.patches);
	pr_info("gflux FMA4 decode passed: forms=64 truncation=1 addressing=1 redzone=1 mpk_scan=1\n");
}

static void __init check_library_decode(void)
{
	/* Representative IFUNC/library encodings, decoded but never executed:
	 * CET, AVX/AVX2/AVX-512, AES, SHA, BMI and ordinary address overrides.
	 * A trailing syscall detects an incorrect instruction boundary too.
	 */
	static const struct {
		u8 length;
		u8 bytes[15];
	} cases[] = {
		{ 4, { 0xf3, 0x0f, 0x1e, 0xfa } }, /* endbr64 */
		{ 3, { 0xc5, 0xf8, 0x77 } }, /* vzeroupper */
		{ 4, { 0xc5, 0xf9, 0xef, 0xc0 } }, /* vpxor */
		{ 5, { 0xc4, 0xe2, 0x7d, 0x58, 0xc0 } }, /* vpbroadcastd */
		{ 6, { 0x62, 0xf1, 0x7d, 0x48, 0xef, 0xc0 } }, /* vpxord */
		{ 5, { 0x66, 0x0f, 0x38, 0xdc, 0xc1 } }, /* aesenc */
		{ 4, { 0x0f, 0x38, 0xcb, 0xc1 } }, /* sha256rnds2 */
		{ 5, { 0xc4, 0xe2, 0xfb, 0xf5, 0xc1 } }, /* pdep */
		{ 5, { 0x67, 0x48, 0x8b, 0x04, 0x24 } }, /* address-size override */
	};
	unsigned int i, size;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		const unsigned int length = cases[i].length;
		u8 input[18], expected[18];
		struct insn insn;

		BUG_ON(decode_user_insn(&insn, cases[i].bytes, length));
		BUG_ON(insn.length != length);
		for (size = 0; size < length; size++)
			BUG_ON(!decode_user_insn(&insn, cases[i].bytes, size));
		memcpy(input, cases[i].bytes, length);
		input[length] = 0x0f; input[length + 1] = 0x05;
		input[length + 2] = 0xc3;
		memcpy(expected, input, length + 3);
		expected[length] = 0xff; expected[length + 1] = 0xd0;
		check_plan(input, length + 3, PAGE_SIZE, expected, 0);
	}
	pr_info("gflux library decode passed: forms=%zu truncation=1 syscall_boundary=1\n",
		ARRAY_SIZE(cases));
}

static void __init check_syscall_prefilter(void)
{
	static const u8 gate[] = { 0xff, 0x14, 0x25, 0x08, 0, 0x10, 0 };
	/* The actual patched libc page ends with this incomplete LEA. */
	static const u8 fragment[] = { 0x48, 0x8d, 0x58 };
	u8 input[32], pair[2];
	struct rewrite_plan plan = { };
	unsigned int i, n, value;

	BUG_ON(analyze_syscalls(fragment, PAGE_SIZE, sizeof(fragment), &plan) || plan.count);
	for (i = 0; i + sizeof(gate) < sizeof(input); i++) {
		memset(input, 0x90, sizeof(input));
		memcpy(input + i, gate, sizeof(gate));
		for (n = 1; n <= sizeof(gate); n++)
			BUG_ON(!syscall_rewrite_candidate(input, i + n));
		BUG_ON(!syscall_rewrite_candidate(input, sizeof(input)));
		input[i] = 0x0f; input[i + 1] = 0x05;
		BUG_ON(!syscall_rewrite_candidate(input, i + 1));
		BUG_ON(!syscall_rewrite_candidate(input, i + 2));
	}
	/* An exhaustive short-stream guard: filtering may admit ordinary
	 * instruction fragments, but must never skip a decoder-produced patch.
	 */
	for (value = 0; value < 65536; value++) {
		struct insn insn;
		unsigned int offset = 0;

		pair[0] = value; pair[1] = value >> 8;
		if (syscall_rewrite_candidate(pair, sizeof(pair)))
			continue;
		BUG_ON((pair[0] == 0x0f && pair[1] == 0x05) ||
		       pair[1] == 0x0f || pair[1] == 0xff);
		BUG_ON(analyze_syscalls(pair, PAGE_SIZE, sizeof(pair), &plan) || plan.count);
		/* Compare to the strict planner for complete ordinary instructions;
		 * do not flood boot logs with expected invalid-fragment diagnostics.
		 */
		while (offset < sizeof(pair) &&
		       !decode_user_insn(&insn, pair + offset, sizeof(pair) - offset) &&
		       insn.length && !insn.emulate_prefix_size)
			offset += insn.length;
		if (offset == sizeof(pair))
			BUG_ON(analyze(pair, PAGE_SIZE, sizeof(pair), &plan) || plan.count);
	}
	kvfree(plan.patches);
	pr_info("gflux syscall prefilter passed: pairs=65536 gate_fragments=1 ordinary_tail=1\n");
}

static void __init check_native_exec_policy(void)
{
	u8 *code = kzalloc(3 * PAGE_SIZE, GFP_KERNEL);
	struct gflux_exec_policy policy = { .start = PAGE_SIZE, .end = 4 * PAGE_SIZE };
	const u8 prefix[] = { 0x0f, 0x01 }, suffix[] = { 0xef, 0x90 };
	static const u8 gs[] = { 0x0f, 0xae, 0xdc }, pkru[] = { 0x0f, 0x01, 0xef };

	BUG_ON(!code);
	memset(code, 0x90, 3 * PAGE_SIZE);
	/* One interior core, one cross-page core and two external edges. */
	memcpy(code + PAGE_SIZE + 64, gs, sizeof(gs));
	BUG_ON(native_exec_policy(code, 3 * PAGE_SIZE, NULL, 0, NULL, 0, &policy));
	BUG_ON(!policy.xol || bitmap_weight(policy.xol, 3) != 1 || !test_bit(1, policy.xol));
	BUG_ON(memcmp(code + PAGE_SIZE + 64, gs, sizeof(gs)));
	bitmap_free(policy.xol); policy.xol = NULL;
	memcpy(code + PAGE_SIZE - 1, pkru, sizeof(pkru));
	BUG_ON(native_exec_policy(code, 3 * PAGE_SIZE, NULL, 0, NULL, 0, &policy));
	BUG_ON(!policy.xol || bitmap_weight(policy.xol, 3) != 2 || !test_bit(0, policy.xol));
	bitmap_free(policy.xol); policy.xol = NULL;
	memset(code, 0x90, 3 * PAGE_SIZE);
	code[0] = 0xef;
	code[3 * PAGE_SIZE - 2] = 0x0f; code[3 * PAGE_SIZE - 1] = 0x01;
	BUG_ON(native_exec_policy(code, 3 * PAGE_SIZE, prefix, 2, suffix, 2, &policy));
	BUG_ON(!policy.xol || bitmap_weight(policy.xol, 3) != 2 ||
	       !test_bit(0, policy.xol) || !test_bit(2, policy.xol));
	bitmap_free(policy.xol);
	kfree(code);
	pr_info("gflux mixed execution policy passed: data_unchanged=1 page_local=1 cross_page=1 external_edges=1\n");
}

static void check_record_sharing(void)
{
	struct gflux_rewrite_state *parent = kzalloc(sizeof(*parent), GFP_KERNEL);
	struct gflux_rewrite_state *child;
	unsigned int i;

	BUG_ON(!parent || reserve_records(parent, 3));
	for (i = 0; i < 3; i++) {
		parent->records->sites[i].address = (i + 1) * PAGE_SIZE;
		parent->records->sites[i].length = 2;
		__set_bit(i, parent->live);
	}
	parent->count = 3;
	BUG_ON(copy_rewrite_state(parent, &child));
	BUG_ON(!child || child->records != parent->records ||
	       refcount_read(&parent->records->refs) != 2);
	__clear_bit(1, child->live); /* A committed child unmap cannot allocate. */
	BUG_ON(!test_bit(1, parent->live));
	BUG_ON(reserve_records(child, 1));
	BUG_ON(child->records == parent->records || child->count != 2 ||
	       child->records->sites[1].address != 3 * PAGE_SIZE);
	child->records->sites[0].address = 9 * PAGE_SIZE;
	BUG_ON(parent->records->sites[0].address != PAGE_SIZE);
	free_rewrite_state(child);
	__clear_bit(0, parent->live);
	BUG_ON(reserve_records(parent, 1));
	BUG_ON(parent->count != 2 || parent->records->sites[0].address != 2 * PAGE_SIZE);
	bitmap_zero(parent->live, parent->records->capacity);
	parent->epoch = 17;
	/* A fresh child has no stale readers; empty state needs no allocation. */
	BUG_ON(copy_rewrite_state(parent, &child));
	BUG_ON(child);
	free_rewrite_state(child);
	free_rewrite_state(parent);
	pr_info("gflux rewrite sharing passed: immutable_clone=1 private_discard=1 detach=1 compact=1\n");
}

static void check_image_prefix(void)
{
#ifdef CONFIG_GFLUX_MPK
	static const u8 call[] = { 0xe8, 0x0f, 0xae, 0xd8, 0xff };
	static const u8 gs32[] = { 0xf3, 0x0f, 0xae, 0xd8 };
	static const u8 gs64[] = { 0xf3, 0x48, 0x0f, 0xae, 0xdf };
	static const u8 reordered[] = { 0x48, 0xf3, 0x0f, 0xae, 0xd8 };
	static const u8 segment[] = { 0xf3, 0x64, 0x0f, 0xae, 0xd8 };
	static const u8 rex_edge[] = { 0x48, 0x0f, 0xae, 0xd8 };
	static const u8 wrpkru[] = { 0xe8, 0x0f, 0x01, 0xef, 0xff };

	BUG_ON(image_sensitive_bytes(call, 1));
	BUG_ON(!image_sensitive_bytes(gs32, 1) || !image_sensitive_bytes(gs64, 2) ||
	       !image_sensitive_bytes(reordered, 2) || !image_sensitive_bytes(segment, 2) ||
	       !image_sensitive_bytes(rex_edge, 1) || !image_sensitive_bytes(call + 1, 0) ||
	       !image_sensitive_bytes(wrpkru, 1));
	/* Untrusted code still uses the stricter core-byte policy. */
	BUG_ON(!sensitive_bytes(call + 1));
	pr_info("gflux image prefix policy passed: displacement=1 prefixed_gs=1 edge=1 wrpkru=1 app_unchanged=1\n");
#endif
}

static int __init rewrite_state_selftest(void)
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
	static const u8 flux_sigreturn[] = { 0x48, 0xc7, 0xc0, 15, 0, 0, 0,
		0xff, 0x14, 0x25, 0x08, 0, 0x10, 0 };
	static const u8 flux_sigreturn_result[] = { 0x48, 0xc7, 0xc0, 15, 0, 0, 0,
		0xff, 0x24, 0x25, 0x18, 0, 0x10, 0 };
	static const u8 prefixed[] = { 0xf3, 0x0f, 0x05 };
	static const u8 syscall[] = { 0x0f, 0x05 };
	static const u8 padding[] = { 0x90, 0, 0, 0 };
	static const u8 truncated[] = { 0x0f };

	check_mpk_plan();
	check_image_prefix();
	check_fma4_decode();
	check_library_decode();
	check_syscall_prefilter();
	check_native_exec_policy();
	check_record_sharing();
	check_plan(simple, sizeof(simple), PAGE_SIZE, simple_result, 0);
	check_plan(embedded, sizeof(embedded), PAGE_SIZE, embedded, 0);
	check_plan(redzone, sizeof(redzone), PAGE_SIZE, redzone_result, 0);
	check_plan(redzone_only, sizeof(redzone_only), PAGE_SIZE, redzone_only, 0);
	check_plan(bad_redzone, sizeof(bad_redzone), PAGE_SIZE, NULL, -ENOEXEC);
	check_plan(sigreturn, sizeof(sigreturn), PAGE_SIZE, sigreturn_result, 0);
	check_plan(flux_sigreturn, sizeof(flux_sigreturn), PAGE_SIZE, flux_sigreturn_result, 0);
	check_plan(prefixed, sizeof(prefixed), PAGE_SIZE, NULL, -ENOEXEC);
	check_plan(syscall, sizeof(syscall), PAGE_SIZE - 1, NULL, -ENOEXEC);
	check_plan(padding, sizeof(padding), PAGE_SIZE, padding, 0);
	check_plan(truncated, sizeof(truncated), PAGE_SIZE, NULL, -ENOEXEC);
	pr_info("gflux rewrite analysis passed: boundaries=1 redzone=1 sigreturn=1 rejection=1\n");
	return 0;
}
late_initcall(rewrite_state_selftest);
