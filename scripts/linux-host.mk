# Runtime userspace is Rust; these knobs describe only the guest build.
define flux_host_configure
$(call flux_set_config_var,POSIX,y)
endef
