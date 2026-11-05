//! Passive ABI and COW tests. No kernel CPU entry, device ownership or privileged
//! host operation is performed by this test fixture.
use gflux_backend_linux::kernel::Kernel;
use std::fs;
use std::path::PathBuf;
use std::process::Command;

struct Fixture(PathBuf);
impl Drop for Fixture {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn fixture() -> Fixture {
    let path = std::env::temp_dir().join(format!("gflux-kernel-abi-{}", std::process::id()));
    fs::create_dir_all(&path).unwrap();
    let source = r#"
#include <gflux/native.h>
static struct gflux_native_description description = {
 .magic=GFLUX_NATIVE_MAGIC, .version=GFLUX_NATIVE_VERSION, .arch=GFLUX_NATIVE_X86,
 .bytes=88, .max_cpus=1, .host_bytes=88, .ops_bytes=96, .uipi_bytes=64,
 .physical_base=0x700000000000UL, .rodata_address=0x100000, .signal_slots=64,
};
const struct gflux_native_description *gflux_native_describe(void) { return &description; }
int gflux_native_start(const struct gflux_native_host *host, const char *cmd) { return -1; }
long flux_syscall_env(int nr, long a,long b,long c,long d,long e,long f) { return -1; }
long flux_kernel_exec(const char *p,char **a,char **e) { return -1; }
int flux_signal_handler(int s,void *i,void *c,unsigned p,int n,int e) { return 0; }
void flux_rewrite_state_lock(void) {}
void flux_rewrite_state_unlock(void) {}
void flux_syscall_fast(void) {}
void flux_syscall(void) {}
void flux_syscall_dispatch(void) {}
void flux_syscall_sigreturn_nostack(void) {}
void flux_uintr_handler(void) {}
void flux_uintr_signal_stack(void) {}
int shared_marker;
void change_marker(void) { shared_marker=37; }
int read_marker(void) { return shared_marker; }
"#;
    fs::write(path.join("fixture.c"), source).unwrap();
    let include = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../abi/include");
    let output = Command::new("cc")
        .arg("-shared")
        .arg("-fPIC")
        .arg("-Wl,-Bsymbolic")
        .arg("-I")
        .arg(include)
        .arg(path.join("fixture.c"))
        .arg("-o")
        .arg(path.join("kernel.so"))
        .output()
        .unwrap();
    assert!(
        output.status.success(),
        "{}",
        String::from_utf8_lossy(&output.stderr)
    );
    Fixture(path)
}

#[test]
#[cfg(target_arch = "x86_64")]
fn writable_libos_globals_are_shared_across_host_cow_views() {
    let fixture = fixture();
    let path = fixture.0.join("kernel.so");
    let kernel = unsafe { Kernel::open(&path) }.unwrap();
    assert_eq!(kernel.description().max_cpus, 1);
    let library = unsafe { libloading::Library::new(&path) }.unwrap();
    let change: unsafe extern "C" fn() = unsafe { *library.get(b"change_marker\0").unwrap() };
    let read: unsafe extern "C" fn() -> i32 = unsafe { *library.get(b"read_marker\0").unwrap() };
    assert_eq!(unsafe { read() }, 0);
    // After fork the child performs only an allocation-free C store and _exit.
    // A private DSO data mapping would leave the parent's marker unchanged.
    let child = unsafe { libc::fork() };
    assert!(child >= 0);
    if child == 0 {
        unsafe {
            change();
            libc::_exit(0);
        }
    }
    let mut status = 0;
    assert_eq!(unsafe { libc::waitpid(child, &mut status, 0) }, child);
    assert_eq!(status, 0);
    assert_eq!(unsafe { read() }, 37);
}

#[test]
#[ignore = "requires a built native LibOS shared library"]
fn actual_libos_exports_match_the_rust_abi() {
    let path = std::env::var_os("GFLUX_TEST_KERNEL").expect("set GFLUX_TEST_KERNEL");
    let kernel = unsafe { Kernel::open(&PathBuf::from(path)) }.unwrap();
    assert!(kernel.description().max_cpus > 0);
}
