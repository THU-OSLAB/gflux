.PHONY: all build build-r0 build-r3 build-r3-image build-oci-image build-glibc build-libc-init build-env check check-patched check-r3-abi check-r3-abi-patched test run clean doctor

R3_ABI_TEST := target/gflux-r3-notify-abi-test
R0_NOTIFY_PROBE_OBJECT := target/gflux-r0-notification-probe.o
R3_EXCEPTION_TEST := target/gflux-r3-exception-test
R3_UAPI_TEST := target/gflux-r3-uapi-test
R3_TIMER_TEST := target/gflux-r3-timer-test
R3_TOPOLOGY_TEST := target/gflux-r3-topology-test
R3_IRQ_STACK_TEST := target/gflux-r3-irq-stack-test
R3_IRQ_STACK_NO_MPK_TEST := target/gflux-r3-irq-stack-no-mpk-test
R3_RETURN_FLAGS_TEST := target/gflux-r3-return-flags-test

all: build

build: build-r0 build-env

build-r0:
	./scripts/build-r0.sh

build-r3:
	./scripts/build-r3.sh

build-r3-image:
	./scripts/build-r3-image.sh

build-oci-image:
	./scripts/build-oci-image.sh

build-glibc:
	./scripts/build-glibc.sh

build-libc-init: build-glibc
	./scripts/build-libc-init.sh

build-env:
	cargo build --release -p gflux-env

check:
	python3 scripts/linux-patches.py --expect base check
	python3 scripts/linux-patches.py run -- $(MAKE) check-patched

check-patched:
	python3 tests/unit/test-r3-compdb.py
	python3 tests/unit/test-linux-patches.py
	while read -r patch; do git apply --reverse --check --directory=gflux-r3 "patches/linux/$$patch" || exit; done < patches/linux/series
	python3 scripts/check-linux-restorations.py
	cargo fmt --all -- --check
	cargo clippy -p gflux-env --all-targets -- -D warnings
	cargo test -p gflux-env
	cargo clippy -p gflux-r0 --target x86_64-unknown-none -- -D warnings
	cargo test -p gflux-r0 --target x86_64-unknown-linux-gnu
	./tests/unit/check-r0-perf.sh
	$(MAKE) check-r3-abi-patched

check-r3-abi:
	python3 scripts/linux-patches.py run -- $(MAKE) check-r3-abi-patched

check-r3-abi-patched: $(R3_ABI_TEST) $(R0_NOTIFY_PROBE_OBJECT) $(R3_EXCEPTION_TEST) $(R3_UAPI_TEST) $(R3_TIMER_TEST) $(R3_TOPOLOGY_TEST) $(R3_RETURN_FLAGS_TEST) $(R3_IRQ_STACK_TEST) $(R3_IRQ_STACK_NO_MPK_TEST)
	./$(R3_ABI_TEST)
	./$(R3_EXCEPTION_TEST)
	./$(R3_UAPI_TEST)
	./$(R3_TIMER_TEST)
	./$(R3_TOPOLOGY_TEST)
	./$(R3_RETURN_FLAGS_TEST)
	./$(R3_IRQ_STACK_TEST)
	./$(R3_IRQ_STACK_NO_MPK_TEST)
	python3 tests/unit/test-r3-elf.py $(R3_UAPI_TEST) $(R3_EXCEPTION_TEST)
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
	python3 tests/unit/test-r3-strlen.py --cc $(CC)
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
	$(CC) -O2 -Wall -Wextra -Werror -pthread -Igflux-r3/arch/gflux/include/uapi -fsyntax-only \
		tests/apps/native-tlb-residency.c tests/apps/native-tlb-groups.c tests/apps/native-tlb-revoke.c
	test -s $(R0_NOTIFY_PROBE_OBJECT)

$(R3_IRQ_STACK_TEST) $(R3_IRQ_STACK_NO_MPK_TEST): tests/abi/irq_stack.c tests/abi/irq_stack.S \
		gflux-r3/arch/gflux/include/asm/irq_stack.h gflux-r3/arch/gflux/include/asm/stack_layout.h
	mkdir -p target
	$(CC) -O2 -Wall -Wextra -Werror $(if $(filter $(R3_IRQ_STACK_TEST),$@),-DCONFIG_GFLUX_MPK) \
		-Igflux-r3/arch/gflux/include tests/abi/irq_stack.c tests/abi/irq_stack.S -o $@

$(R3_TOPOLOGY_TEST): tests/abi/cache-topology.c gflux-r3/arch/gflux/include/asm/cache_topology.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Igflux-r3/arch/gflux/include $< -o $@

$(R3_RETURN_FLAGS_TEST): tests/abi/return_flags.c gflux-r3/arch/gflux/include/asm/return_flags.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Igflux-r3/arch/gflux/include $< -o $@

$(R3_TIMER_TEST): tests/abi/timer.c gflux-r3/arch/gflux/include/uapi/gflux/timer.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Igflux-r3/arch/gflux/include $< -o $@

$(R3_UAPI_TEST): tests/abi/uapi.c $(wildcard gflux-r3/arch/gflux/include/uapi/gflux/*.h)
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Igflux-r3/arch/gflux/include $< -o $@

$(R3_EXCEPTION_TEST): tests/abi/exception_policy.c gflux-r3/arch/gflux/include/asm/exception.h \
		gflux-r3/arch/gflux/include/uapi/gflux/exception.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Igflux-r3/arch/gflux/include $< -o $@

$(R3_ABI_TEST): tests/abi/notify_abi.c \
		tests/abi/notify_frame.h \
		gflux-r3/arch/gflux/include/asm/notify.h \
		gflux-r3/arch/gflux/include/asm/r0_call.h \
		gflux-r3/arch/gflux/include/uapi/gflux/boot.h \
		gflux-r3/arch/gflux/include/uapi/gflux/context.h \
		gflux-r3/arch/gflux/include/uapi/gflux/syscall.h \
		gflux-r3/arch/gflux/include/uapi/gflux/syscall_defs.h \
		gflux-r3/arch/gflux/include/uapi/gflux/abi.h
	mkdir -p target
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -pthread \
		-Igflux-r3/arch/gflux/include $< -o $@

$(R0_NOTIFY_PROBE_OBJECT): tests/r0/bootstrap/notification.S
	mkdir -p target
	$(CC) -c $< -o $@

test: build-r0
	./tests/integration/smoke-r0.sh

run: build-r0
	./scripts/run-r0.sh

doctor:
	cargo run --quiet -p gflux-env -- doctor

clean:
	cargo clean
