.PHONY: all build build-uos build-linux build-libos-image build-oci-image build-glibc build-libc-init build-manager check check-patched check-linux-abi check-linux-abi-patched test run clean doctor

L2_ABI_TEST := target/linux-notify-abi-test
L1_NOTIFY_PROBE_OBJECT := target/gflux-l1-notification-probe.o
L2_EXCEPTION_TEST := target/linux-exception-test
L2_UAPI_TEST := target/linux-uapi-test
L2_TIMER_TEST := target/linux-timer-test
L2_TOPOLOGY_TEST := target/linux-topology-test
L2_IRQ_STACK_TEST := target/linux-irq-stack-test
L2_IRQ_STACK_NO_MPK_TEST := target/linux-irq-stack-no-mpk-test
L2_RETURN_FLAGS_TEST := target/linux-return-flags-test

all: build

build: build-uos build-manager

build-uos:
	./scripts/build-uos.sh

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
	python3 tests/unit/test-kernel-port.py
	cargo test -p gflux-abi --features alloc
	cargo test -p gflux-init
	cargo test -p gflux-l1-linux
	cargo fmt --all -- --check
	cargo clippy -p gflux-manager --all-targets -- -D warnings
	cargo test -p gflux-manager
	cargo clippy -p gflux-l1-uos --target x86_64-unknown-none -- -D warnings
	cargo test -p gflux-l1-uos --target x86_64-unknown-linux-gnu
	$(MAKE) check-linux-abi-patched

check-linux-abi:
	python3 scripts/linux-patches.py run -- $(MAKE) check-linux-abi-patched

check-linux-abi-patched: $(L2_ABI_TEST) $(L1_NOTIFY_PROBE_OBJECT) $(L2_EXCEPTION_TEST) $(L2_UAPI_TEST) $(L2_TIMER_TEST) $(L2_TOPOLOGY_TEST) $(L2_RETURN_FLAGS_TEST) $(L2_IRQ_STACK_TEST) $(L2_IRQ_STACK_NO_MPK_TEST)
	./$(L2_ABI_TEST)
	./$(L2_EXCEPTION_TEST)
	./$(L2_UAPI_TEST)
	./$(L2_TIMER_TEST)
	./$(L2_TOPOLOGY_TEST)
	./$(L2_RETURN_FLAGS_TEST)
	./$(L2_IRQ_STACK_TEST)
	./$(L2_IRQ_STACK_NO_MPK_TEST)
	python3 tests/unit/test-linux-elf.py $(L2_UAPI_TEST) $(L2_EXCEPTION_TEST)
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
	$(CC) -O2 -Wall -Wextra -Werror -pthread -fsyntax-only \
		tests/apps/native-path-bench.c tests/apps/native-fork-path-bench.c \
		tests/apps/native-smp-bench.c tests/apps/native-mm-lock-bench.c tests/apps/exec-image.c \
		tests/apps/syscall-dispatch.c tests/apps/native-fault-state.c tests/apps/native-rseq-return.c \
		tests/apps/native-kernel-pkey.c \
		tests/apps/mempolicy-query.c tests/apps/ptrace-runtime.c
	$(CC) -O2 -Wall -Wextra -Werror -pthread -mavx512f -mavx512bw -fsyntax-only \
		tests/apps/native-call-fenv.c tests/apps/native-call-process.c tests/apps/native-avx-switch.c
	$(CC) -O2 -Wall -Wextra -Werror -pthread -Il2/arch/gflux/include/uapi -fsyntax-only \
		tests/apps/native-tlb-residency.c tests/apps/native-tlb-groups.c tests/apps/native-tlb-revoke.c
	test -s $(L1_NOTIFY_PROBE_OBJECT)

$(L2_IRQ_STACK_TEST) $(L2_IRQ_STACK_NO_MPK_TEST): tests/abi/irq_stack.c tests/abi/irq_stack.S \
		l2/arch/gflux/include/asm/irq_stack.h l2/arch/gflux/include/asm/stack_layout.h
	mkdir -p target
	$(CC) -O2 -Wall -Wextra -Werror $(if $(filter $(L2_IRQ_STACK_TEST),$@),-DCONFIG_GFLUX_MPK) \
		-Il2/arch/gflux/include tests/abi/irq_stack.c tests/abi/irq_stack.S -o $@

$(L2_TOPOLOGY_TEST): tests/abi/cache-topology.c l2/arch/gflux/include/asm/cache_topology.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Il2/arch/gflux/include $< -o $@

$(L2_RETURN_FLAGS_TEST): tests/abi/return_flags.c l2/arch/gflux/include/asm/return_flags.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Il2/arch/gflux/include $< -o $@

$(L2_TIMER_TEST): tests/abi/timer.c l2/arch/gflux/include/uapi/gflux/timer.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Il2/arch/gflux/include $< -o $@

$(L2_UAPI_TEST): tests/abi/uapi.c $(wildcard l2/arch/gflux/include/uapi/gflux/*.h)
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Il2/arch/gflux/include $< -o $@

$(L2_EXCEPTION_TEST): tests/abi/exception_policy.c l2/arch/gflux/include/asm/exception.h \
		l2/arch/gflux/include/uapi/gflux/exception.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Il2/arch/gflux/include $< -o $@

$(L2_ABI_TEST): tests/abi/notify_abi.c \
		tests/abi/notify_frame.h \
		l2/arch/gflux/include/asm/notify.h \
		l2/arch/gflux/include/asm/r0_call.h \
		l2/arch/gflux/include/uapi/gflux/boot.h \
		l2/arch/gflux/include/uapi/gflux/context.h \
		l2/arch/gflux/include/uapi/gflux/syscall.h \
		l2/arch/gflux/include/uapi/gflux/syscall_defs.h \
		l2/arch/gflux/include/uapi/gflux/abi.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -pthread \
		-Il2/arch/gflux/include $< -o $@

$(L1_NOTIFY_PROBE_OBJECT): tests/monitor/bootstrap/notification.S
	mkdir -p target
	$(CC) -c $< -o $@

test: build-uos
	./tests/integration/smoke-monitor.sh

run: build-uos
	./scripts/run-uos.sh

doctor:
	cargo run --quiet -p gflux-manager -- doctor

clean:
	cargo clean
