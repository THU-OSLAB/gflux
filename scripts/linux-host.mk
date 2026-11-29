# Runtime userspace is Rust; these knobs describe only the guest build.
define gflux_host_configure
$(call gflux_set_config_var,POSIX,y)
endef
