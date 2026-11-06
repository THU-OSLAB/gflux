.PHONY: all build build-monitor build-linux build-libos-image build-oci-image build-glibc build-libc-init build-manager check check-patched check-linux-abi check-linux-abi-patched test run clean doctor

R3_ABI_TEST := target/linux-notify-abi-test
R0_NOTIFY_PROBE_OBJECT := target/gflux-monitor-notification-probe.o
R3_EXCEPTION_TEST := target/linux-exception-test
R3_UAPI_TEST := target/linux-uapi-test
R3_TIMER_TEST := target/linux-timer-test
R3_TOPOLOGY_TEST := target/linux-topology-test
R3_IRQ_STACK_TEST := target/linux-irq-stack-test
R3_IRQ_STACK_NO_MPK_TEST := target/linux-irq-stack-no-mpk-test
R3_RETURN_FLAGS_TEST := target/linux-return-flags-test

all: build

build: build-monitor build-manager

build-monitor:
	./scripts/build-monitor.sh

build-linux:
	./scripts/build-linux.sh

build-libos-image:
	./scripts/build-libos-image.sh

build-oci-image:
	./scripts/build-oci-image.sh

build-glibc:
	./scripts/build-glibc.sh

build-libc-init: build-glibc
	./scripts/build-libc-init.sh

build-manager:
	cargo build --release -p gflux-manager

check:
	python3 scripts/linux-patches.py --expect base check
	python3 scripts/linux-patches.py run -- $(MAKE) check-patched

check-patched:
	python3 tests/unit/test-workspace.py
	python3 tests/unit/test-kernel-layout.py
	python3 tests/unit/test-kernel-port.py
	python3 tests/unit/test-versioned-entry.py
	python3 tests/unit/test-versioned-kallsyms.py
	python3 tests/unit/test-ltp-parity.py
	python3 tests/unit/test-native-alias-lock.py
	cargo test -p gflux-abi --features alloc
	cargo test -p gflux-init
	cargo test -p gflux-backend-linux
	python3 tests/unit/test-linux-compdb.py
	python3 tests/unit/test-linux-patches.py
	while read -r patch; do git apply --reverse --check --directory=kernel/linux-$(KERNEL_VERSION) "$(GFLUX_KERNEL_PATCHES)/monitor/$$patch" || exit; done < $(GFLUX_KERNEL_PATCHES)/monitor/series
	python3 scripts/check-linux-restorations.py
	cargo fmt --all -- --check
	cargo clippy -p gflux-manager --all-targets -- -D warnings
	cargo test -p gflux-manager
	cargo clippy -p gflux-backend-monitor --target x86_64-unknown-none -- -D warnings
	cargo test -p gflux-backend-monitor --target x86_64-unknown-linux-gnu
	./tests/unit/check-monitor-perf.sh
	$(MAKE) check-linux-abi-patched

check-linux-abi:
	python3 scripts/linux-patches.py run -- $(MAKE) check-linux-abi-patched

check-linux-abi-patched: $(R3_ABI_TEST) $(R0_NOTIFY_PROBE_OBJECT) $(R3_EXCEPTION_TEST) $(R3_UAPI_TEST) $(R3_TIMER_TEST) $(R3_TOPOLOGY_TEST) $(R3_RETURN_FLAGS_TEST) $(R3_IRQ_STACK_TEST) $(R3_IRQ_STACK_NO_MPK_TEST)
	./$(R3_ABI_TEST)
	./$(R3_EXCEPTION_TEST)
	./$(R3_UAPI_TEST)
	./$(R3_TIMER_TEST)
	./$(R3_TOPOLOGY_TEST)
	./$(R3_RETURN_FLAGS_TEST)
	./$(R3_IRQ_STACK_TEST)
	./$(R3_IRQ_STACK_NO_MPK_TEST)
	python3 tests/unit/test-linux-elf.py $(R3_UAPI_TEST) $(R3_EXCEPTION_TEST)
	python3 tests/unit/test-wake-hook.py --cc $(CC)
	python3 tests/unit/test-pte-publication.py --cc $(CC)
	python3 tests/unit/test-pte-protection.py --cc $(CC)
	python3 tests/unit/test-fork-pte.py --cc $(CC)
	python3 tests/unit/test-migration-pte.py --cc $(CC)
	python3 tests/unit/test-exec-scan.py --cc $(CC)
	python3 tests/unit/test-image-scan.py --cc $(CC)
	python3 tests/unit/test-exec-analysis-cache.py --cc $(CC)
	python3 tests/unit/test-trace-enums.py --cc $(CC)
	python3 tests/unit/test-jitterentropy-validation.py --cc $(CC)
	python3 tests/unit/test-linux-strlen.py --cc $(CC)
	python3 tests/unit/test-guest-fault-driver.py
	python3 tests/unit/test-syscall-entry.py --cc $(CC)
	$(CC) -O2 -Wall -Wextra -Werror -pthread -fsyntax-only \
		tests/apps/native-path-bench.c tests/apps/native-fork-path-bench.c \
		tests/apps/native-smp-bench.c tests/apps/native-mm-lock-bench.c tests/apps/exec-image.c \
		tests/apps/syscall-dispatch.c tests/apps/native-fault-state.c tests/apps/native-rseq-return.c \
		tests/apps/native-kernel-pkey.c \
		tests/apps/mempolicy-query.c tests/apps/ptrace-runtime.c
	$(CC) -O2 -Wall -Wextra -Werror -pthread -mavx512f -mavx512bw -fsyntax-only \
		tests/apps/native-call-fenv.c tests/apps/native-call-process.c tests/apps/native-avx-switch.c
	$(CC) -O2 -Wall -Wextra -Werror -pthread -Ikernel/arch/gflux/include/uapi -fsyntax-only \
		tests/apps/native-tlb-residency.c tests/apps/native-tlb-groups.c tests/apps/native-tlb-revoke.c
	test -s $(R0_NOTIFY_PROBE_OBJECT)

$(R3_IRQ_STACK_TEST) $(R3_IRQ_STACK_NO_MPK_TEST): tests/abi/irq_stack.c tests/abi/irq_stack.S \
		kernel/arch/gflux/include/asm/irq_stack.h kernel/arch/gflux/include/asm/stack_layout.h
	mkdir -p target
	$(CC) -O2 -Wall -Wextra -Werror $(if $(filter $(R3_IRQ_STACK_TEST),$@),-DCONFIG_GFLUX_MPK) \
		-Ikernel/arch/gflux/include tests/abi/irq_stack.c tests/abi/irq_stack.S -o $@

$(R3_TOPOLOGY_TEST): tests/abi/cache-topology.c kernel/arch/gflux/include/asm/cache_topology.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Ikernel/arch/gflux/include $< -o $@

$(R3_RETURN_FLAGS_TEST): tests/abi/return_flags.c kernel/arch/gflux/include/asm/return_flags.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Ikernel/arch/gflux/include $< -o $@

$(R3_TIMER_TEST): tests/abi/timer.c kernel/arch/gflux/include/uapi/gflux/timer.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Ikernel/arch/gflux/include $< -o $@

$(R3_UAPI_TEST): tests/abi/uapi.c $(wildcard kernel/arch/gflux/include/uapi/gflux/*.h)
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Ikernel/arch/gflux/include $< -o $@

$(R3_EXCEPTION_TEST): tests/abi/exception_policy.c kernel/arch/gflux/include/asm/exception.h \
		kernel/arch/gflux/include/uapi/gflux/exception.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Ikernel/arch/gflux/include $< -o $@

$(R3_ABI_TEST): tests/abi/notify_abi.c \
		tests/abi/notify_frame.h \
		kernel/arch/gflux/include/asm/notify.h \
		kernel/arch/gflux/include/asm/r0_call.h \
		kernel/arch/gflux/include/uapi/gflux/boot.h \
		kernel/arch/gflux/include/uapi/gflux/context.h \
		kernel/arch/gflux/include/uapi/gflux/syscall.h \
		kernel/arch/gflux/include/uapi/gflux/syscall_defs.h \
		kernel/arch/gflux/include/uapi/gflux/abi.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -pthread \
		-Ikernel/arch/gflux/include $< -o $@

$(R0_NOTIFY_PROBE_OBJECT): tests/monitor/bootstrap/notification.S
	mkdir -p target
	$(CC) -c $< -o $@

test: build-monitor
	./tests/integration/smoke-monitor.sh

run: build-monitor
	./scripts/run-monitor.sh

doctor:
	cargo run --quiet -p gflux-manager -- doctor

clean:
	cargo clean
