#!/usr/bin/env bash
set -euo pipefail

if [[ ${GFLUX_EXPECT_R3_MPK:-0} == 1 && ${GFLUX_EXPECT_R3_LIBC:-0} != 1 ]]; then
    GFLUX_EXPECT_R3_REGRESSION=1
fi

if [[ ${GFLUX_EXPECT_R3_REGRESSION:-0} == 1 || ${GFLUX_EXPECT_R3_LIBC:-0} == 1 ]]; then
    GFLUX_EXPECT_R3_APP=1
    GFLUX_EXPECT_R3_FAULT=1
fi

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
log_file=$(mktemp)
trap 'rm -f "$log_file"' EXIT
accel=${GFLUX_ACCEL:-tcg}
cpus=${GFLUX_CPUS:-1}
expected_faults_per_ap=32
default_timeout=5s
if [[ ${GFLUX_EXPECT_R3_LOAD:-0} == 1 || ${GFLUX_EXPECT_R3_BOOTSTRAP:-0} == 1 ||
      ${GFLUX_EXPECT_R3_FAULT:-0} == 1 ||
      ${GFLUX_EXPECT_R3_APP:-0} == 1 ]]; then
    default_timeout=20s
fi
run_timeout=${GFLUX_RUN_TIMEOUT:-$default_timeout}

set +e
timeout --foreground "$run_timeout" env GFLUX_ACCEL="$accel" GFLUX_CPUS="$cpus" \
    "$repo_root/scripts/run-monitor.sh" >"$log_file" 2>&1
status=$?
set -e

if [[ $status -ne 0 && $status -ne 124 ]]; then
    cat "$log_file" >&2
    exit "$status"
fi

cat "$log_file"
if [[ -n ${GFLUX_HOST_CPUS:-} ]]; then
    grep -Fq 'gflux-manager: pinned vcpu0' "$log_file"
fi
grep -Fq "[gflux-monitor] smp ready: bsp=0 online=$cpus" "$log_file"
grep -Fq '[gflux-monitor] mpk ' "$log_file"
grep -Fq '[gflux-monitor] address-space switch passed:' "$log_file"
grep -Fq '[gflux-monitor] percpu ready: register=gsbase' "$log_file"
grep -Fq '[gflux-monitor] local TLB fence passed: coordinator_held=1 no_publication=1' "$log_file"
grep -Fq '[gflux-monitor] boot CPU mailbox ready: r3_cpu_mask=' "$log_file"
grep -Fq '[gflux-monitor] sidecar ready: cpu=0 r3_cpu_mask=' "$log_file"
if (( cpus > 1 )); then
    grep -Fq '[gflux-monitor] cpu1 online (GS per-CPU, pinned ring3 idle)' "$log_file"
    grep -Fq '[gflux-monitor] TLB shootdown passed:' "$log_file"
    grep -Fq '[gflux-monitor] cooperative TLB shootdown passed:' "$log_file"
    grep -Fq "[gflux-monitor] page-fault delegation passed: aps=$((cpus - 1)) faults_per_ap=$expected_faults_per_ap" "$log_file"
    grep -Fq '[gflux-monitor] page-fault latency:' "$log_file"
    grep -Fq '[gflux-monitor] MPK return policy passed:' "$log_file"
    grep -Fq '[gflux-monitor] ipi self-test passed:' "$log_file"
    grep -Fq '[gflux-monitor] pending notification passed:' "$log_file"
    grep -Fq '[gflux-monitor] software IRQ enable passed:' "$log_file"
    grep -Fq '[gflux-monitor] notification send gate passed:' "$log_file"
fi
grep -Fq '[gflux-monitor] boot complete' "$log_file"
grep -Fq 'low_boot_unmapped=true' "$log_file"
if [[ ${GFLUX_EXPECT_R3_LOAD:-0} == 1 || ${GFLUX_EXPECT_R3_BOOTSTRAP:-0} == 1 ||
      ${GFLUX_EXPECT_R3_FAULT:-0} == 1 ||
      ${GFLUX_EXPECT_R3_APP:-0} == 1 ]]; then
    grep -Fq '[gflux-monitor] Linux ELF loaded:' "$log_file"
    grep -Fq 'copy_and_bss_verified=true' "$log_file"
fi
if [[ ${GFLUX_EXPECT_R3_BOOTSTRAP:-0} == 1 || ${GFLUX_EXPECT_R3_FAULT:-0} == 1 ||
      ${GFLUX_EXPECT_R3_APP:-0} == 1 ]]; then
    grep -Fq '[linux] entry:' "$log_file"
    grep -Fq 'gflux native PT pool:' "$log_file"
    grep -Fq 'Linux version 6.6' "$log_file"
    grep -Fq 'gflux shared timer delivery:' "$log_file"
    grep -Fq 'Run /init as init process' "$log_file"
    # This gate deliberately proves kernel initialization only, not exec or
    # boot completion. The application gate must also observe userspace output.
    echo 'Linux bootstrap reached init execution attempt (not application success)'
fi
if [[ ${GFLUX_EXPECT_R3_FAULT:-0} == 1 ]]; then
    grep -Fq 'gflux native rewrite test passed: key0_during_publish=1 key1_after_fence=1' "$log_file"
    grep -Fq 'gflux native PTE test passed: cr3_is_linux_pgd=1 hardware_ad=1 pfn_mask=1 swap=1 no_ad_fault=1 boot_probe_absent=1 shared_key2=1' "$log_file"
    grep -Fq 'gflux native PT lifecycle test passed: unlinked=1 fenced=1 rcu_reclaimed=1' "$log_file"
    grep -Fq 'gflux native PCID test passed:' "$log_file"
    grep -Fq 'gflux private PCID fence passed:' "$log_file"
    grep -Fq 'gflux kernel PCID test passed:' "$log_file"
    if (( cpus > 2 )); then
        # R0 timer diagnostics and R3 printk share serial output and can
        # interleave this cosmetic boot line. The callback test below proves
        # the requested R3 CPU count and actual cross-CPU execution.
        grep -Fq "gflux Linux SMP test passed: cpus=$((cpus - 1)) callbacks=$((32 * (cpus - 1)))" "$log_file"
        grep -Fq 'irqoff=1 irq_percpu=1' "$log_file"
        grep -Fq 'gflux cache topology test passed:' "$log_file"
        grep -Fq 'symmetric=1 node_scoped=1' "$log_file"
        grep -Fq 'gflux Linux SMP TLB test passed:' "$log_file"
        grep -Fq 'gflux kernel SMP TLB test passed:' "$log_file"
        grep -Fq 'gflux lazy SMP TLB test passed:' "$log_file"
        grep -Eq 'gflux Linux SMP TLB test passed:.*active_during_fence=1 irqoff_progress=1 replaced_pfn=1 restored=1' "$log_file"
        grep -Eq 'gflux kernel SMP TLB test passed:.*active_during_fence=1 irqoff_progress=1 replaced_pfn=1 restored=1' "$log_file"
        grep -Eq 'gflux lazy SMP TLB test passed:.*active_during_fence=0 irqoff_progress=1 replaced_pfn=1 restored=1 remote_ipis=0' "$log_file"
    fi
    grep -Fq 'gflux native PT reserve test passed:' "$log_file"
    grep -Fq 'gflux FMA4 decode passed: forms=64 truncation=1 addressing=1 redzone=1 mpk_scan=1' "$log_file"
    grep -Fq 'gflux library decode passed: forms=9 truncation=1 syscall_boundary=1' "$log_file"
    grep -Fq 'gflux rewrite sharing passed: immutable_clone=1 private_discard=1 detach=1 compact=1' "$log_file"
    grep -Fq 'gflux native huge PTE test passed: hardware_pmd=1 protection=1 teardown=1' "$log_file"
    grep -Fq 'gflux rewrite transaction test passed: owner_copy=1 competing_copy=1 competing_gup=1 forced_rx_gup=1 kernel_uaccess=1 inflight_copy=1 outstanding_refs=1 owner_scope=1' "$log_file"
    grep -Fq 'gflux copy fault drain: blocked=1 drained=1 value=1 mmap_released=1' "$log_file"
    grep -Fq 'gflux copy retry test passed: cold_write=1 cross_page=1 cold_clear=1 nofault=1 partial=1 zero_tail=1 stack_growth=1 permissions=1' "$log_file"
    grep -Fq 'gflux GS syscall test passed: restore=1 rejected_base_unchanged=1' "$log_file"
    if [[ ${GFLUX_EXPECT_R3_UP:-0} == 1 ]]; then
        grep -Fq 'gflux notification test skipped: CONFIG_SMP=0' "$log_file"
    else
        grep -Fq 'gflux notification test passed: irqoff_pending=1 same_bit_coalesced=1 two_vectors=1 r0_irq_entry=1 rounds=64' "$log_file"
    fi
    grep -Eq 'gflux local PF path passed: pages=64 resume_gate=[0-9]+ fence=0' "$log_file"
    if grep -Fq '[gflux-monitor] mpk enabled' "$log_file"; then
        grep -Fq '[gflux-monitor] Linux xstate isolation passed: pkru_disabled=1 xrstor_preserves_pkru=1' "$log_file"
    fi
    grep -Fq 'gflux direct fault test passed: file_wait=1 task_switch=1 regs_fs_simd=1 fence_preserves_pte=1 irqoff_fixup=1' "$log_file"
    grep -Fq 'gflux lazy root return passed: borrowed_mm=1 kernel_root=1 nofault_fixup=1' "$log_file"
    grep -Fq 'borrowed_root=1 lazy_pairs=32 mm_switches=64' "$log_file"
    # This stage still permits the known missing executable-rewriter frontier,
    # but no warning, kernel bug, protected-r0 failure or unrelated panic.
    if grep -E 'WARNING:|BUG:|fatal|panic:|panicked at|Kernel panic|rejected Linux exception context' "$log_file" |
        grep -vF 'Kernel panic - not syncing: No working init found.'; then
        echo 'Linux direct-fault smoke encountered an unexpected failure' >&2
        exit 1
    fi
    echo 'Linux sleeping direct-fault and task-owned context tests passed'
fi
if [[ ${GFLUX_EXPECT_R3_APP:-0} == 1 ]]; then
    grep -Fq '[gflux-init] application entry reached' "$log_file"
    if grep -E 'application regression FAILED|\[gflux-libc\] FAILED|Kernel panic|WARNING:|BUG:|fatal|panic:' "$log_file"; then
        echo 'Linux application smoke encountered a failure' >&2
        exit 1
    fi
fi
if [[ ${GFLUX_EXPECT_R3_REGRESSION:-0} == 1 ]]; then
    grep -Fq '[gflux-init] DF copy probe' "$log_file"
    grep -Fq '[gflux-init] invalid syscall numbers passed' "$log_file"
    grep -Fq '[gflux-init] syscall number width passed: fast=1 ptrace=1 seccomp=1 orig_ax=1' "$log_file"
    if [[ ${GFLUX_EXPECT_R3_MPK:-0} == 1 ]]; then
        grep -Fq '[gflux-init] local return passed: bad_iret_signal=1 tf_after_pf=1 df_cf=1 shared_tail_ro=1' "$log_file"
    else
        grep -Fq '[gflux-init] local return passed: bad_iret_signal=1 tf_after_pf=1 df_cf=1 shared_tail_ro=skipped_mpk_off' "$log_file"
    fi
    grep -Fq '[gflux-init] regressions passed: user_fault=1 redzone=1 fs_signal_simd=1 jit_restore=1 fork_cow=1 brk_discard=1 rejection_nx=1' "$log_file"
    grep -Fq 'gflux rewrite analysis passed:' "$log_file"
    echo 'Linux application fault/signal/JIT/fork regressions passed'
fi
if [[ ${GFLUX_EXPECT_R3_MPK:-0} == 1 ]]; then
    # Do not require a chance interrupt to print from the return fast path.
    # The explicit five-phase test below verifies committed-return recovery.
    grep -Fq 'gflux MPK image admission passed: gates=' "$log_file"
    grep -Fq 'gflux PKU retry guard passed: first=1 repeated_denied=1 return_tail_denied=1 next_entry=1 invalid_context=1' "$log_file"
    if [[ ${GFLUX_EXPECT_R3_LIBC:-0} == 1 ]]; then
        grep -Fq '[gflux-libc] MPK domain passed: startup=1 threads=1 signal=1 fork_exec=1' "$log_file"
    else
        grep -Fq '[gflux-monitor] local return windows passed: phases=5 complete_context=1' "$log_file"
        grep -Fq 'gflux runtime header isolation passed: fork_private=1 per_cpu_cacheline=1' "$log_file"
        grep -Fq '[gflux-init] MPK regressions passed: app_pkru=1 kernel_key=1 shared_ro=1 wrpkru=1 wrgsbase=1 residual_mov=1 residual_cmp=1 cross_page=1 gs_repair=1 xrstor=1 xol=1 file_refault=1' "$log_file"
    fi
fi
if [[ ${GFLUX_EXPECT_R3_LIBC:-0} == 1 ]]; then
    if (( cpus > 2 )); then
        grep -Fq "[gflux-libc] SMP passed: cpus=$((cpus - 1)) rounds=8 affinity=1 migration=1 tls=1 cold_fault=1 shared_mprotect=1" "$log_file"
    fi
    grep -Fq 'gflux VMA admission test passed: fixed=1 boundaries=1 hints=1 brk_aslr=256 stack_guard=1' "$log_file"
    grep -Fq '[gflux-libc] reserved mapping admission passed' "$log_file"
    grep -Fq '[gflux-libc] exec child passed' "$log_file"
    grep -Fq '[gflux-libc] regressions passed: startup_tls=1 pthread_futex=1 signal=1 clock=1 ramfs=1 fork_exec=1 thread_rounds=16 exec_rounds=16' "$log_file"
    echo 'Linux static-libc application regressions passed'
fi
