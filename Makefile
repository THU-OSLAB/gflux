.PHONY: all build build-r0 build-env check test run clean doctor

all: build

build: build-r0 build-env

build-r0:
	./scripts/build-r0.sh

build-env:
	cargo build --release -p gflux-env

check:
	cargo fmt --all -- --check
	cargo clippy -p gflux-env --all-targets -- -D warnings
	cargo test -p gflux-env
	cargo clippy -p gflux-r0 --target x86_64-unknown-none -- -D warnings
	cargo test -p gflux-r0 --lib --target x86_64-unknown-linux-gnu

test: build-r0
	./scripts/smoke-r0.sh

run: build-r0
	./scripts/run-r0.sh

doctor:
	cargo run --quiet -p gflux-env -- doctor

clean:
	cargo clean
