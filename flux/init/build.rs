use std::env;
use std::path::Path;

fn main() {
    for name in ["GFLUX_GLIBC_PREFIX", "GFLUX_INIT_CC"] {
        println!("cargo:rerun-if-env-changed={name}");
    }
    if let Some(prefix) = env::var_os("GFLUX_GLIBC_PREFIX") {
        println!(
            "cargo:rerun-if-changed={}",
            Path::new(&prefix).join("lib").display()
        );
    }
    println!("cargo:rerun-if-changed=../../scripts/init-linker.sh");
}
