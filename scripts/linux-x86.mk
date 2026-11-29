# x86 is the only supported ISA, so no ISA selection exists.
KCONFIG ?= linux_full_defconfig

define gflux_arch_configure
$(call gflux_set_config_var,LOCAL_TIMER,n)
endef
