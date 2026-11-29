.PHONY: all build build-uos build-linux build-guest-image build-manager check run clean doctor

all: build

build: build-uos build-manager

build-uos:
	./scripts/build-uos.sh

build-linux:
	./scripts/build-linux.sh

build-guest-image:
	./scripts/build-guest-image.sh

build-manager:
	cargo build --release -p gflux-manager

check:
	python3 scripts/linux-patches.py --expect base check
	python3 scripts/linux-patches.py run -- $(MAKE) check-patched

check-patched:
	cargo test -p gflux-abi --features alloc
	cargo test -p gflux-init
	cargo test -p gflux-host-linux
	cargo fmt --all -- --check
	cargo clippy -p gflux-manager --all-targets -- -D warnings
	cargo test -p gflux-manager
	cargo clippy -p gflux-host-uos --target x86_64-unknown-none -- -D warnings
	cargo test -p gflux-host-uos --target x86_64-unknown-linux-gnu

run: build-uos
	./scripts/run-uos.sh

doctor:
	cargo run --quiet -p gflux-manager -- doctor

clean:
	cargo clean
