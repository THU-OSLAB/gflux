# x86 is the only supported ISA, so no ISA selection exists.
KCONFIG ?= native_full_defconfig

define flux_arch_configure
$(call flux_set_config_var,LOCAL_TIMER,n)
endef
