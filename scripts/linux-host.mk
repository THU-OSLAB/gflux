# Runtime userspace is Rust; these knobs describe only the LibOS build.
define flux_host_configure
$(call flux_set_config_var,POSIX,y)
$(if $(filter y,$(CONFIG_GFLUX_FNET) $(CONFIG_GFLUX_SPDK)),$(error FNET/SPDK services are not available in the Rust Linux backend))
endef
