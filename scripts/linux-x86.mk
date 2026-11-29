# x86 is the only supported ISA, so no ISA selection exists.
KCONFIG ?= native_full_defconfig
UINTR ?= 1

define flux_arch_configure
$(call flux_set_config_var,UINTR,$(if $(call flux_flag_enabled,$(UINTR)),y,n))
$(if $(filter n,$(CONFIG_GFLUX_UINTR)),$(if $(filter y,$(CONFIG_GFLUX_MPK)),$(error The MPK signal hooks require UINTR=1)))
$(call flux_set_config_var,LOCAL_TIMER,n)
endef
