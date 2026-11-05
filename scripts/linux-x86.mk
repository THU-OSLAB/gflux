KCONFIG ?= linux66_compat_defconfig


define flux_arch_configure
$(call flux_set_config_var,UINTR,y)
$(call flux_set_config_var,LOCAL_TIMER,n)
endef
