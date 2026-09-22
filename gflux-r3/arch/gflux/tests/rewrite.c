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
		BUG_ON(analyze_mpk(cases[i].bytes, PAGE_SIZE, cases[i].length, &plan));
		BUG_ON(plan.count != 1 || plan.patches[0].kind != cases[i].kind);
		BUG_ON(scan_plan(cases[i].bytes, cases[i].length, &plan, NULL, 0, NULL, 0));
		plan.count = 0;
	}
	BUG_ON(scan_plan(head, sizeof(head), &plan, tail, sizeof(tail), NULL, 0) != -ENOEXEC);
	BUG_ON(scan_plan(tail, sizeof(tail), &plan, NULL, 0, head, 1) != -ENOEXEC);
	BUG_ON(scan_plan(gs_head, sizeof(gs_head), &plan, gs_tail, sizeof(gs_tail), NULL, 0) != -ENOEXEC);
	BUG_ON(analyze_mpk(wrpkru, PAGE_SIZE - 1, sizeof(wrpkru), &plan) != -ENOEXEC);
	kvfree(plan.patches);
}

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
	static const u8 prefixed[] = { 0xf3, 0x0f, 0x05 };
	static const u8 syscall[] = { 0x0f, 0x05 };
	static const u8 padding[] = { 0x90, 0, 0, 0 };
	static const u8 truncated[] = { 0x0f };

	check_mpk_plan();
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
	pr_info("gflux rewrite analysis passed: boundaries=1 redzone=1 sigreturn=1 rejection=1\n");
	return 0;
}
late_initcall(rewrite_state_selftest);
