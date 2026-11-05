KCONFIG ?= riscv_defconfig



define flux_arch_configure
$(call flux_set_config_var,UINTR,y)
$(call flux_set_config_var,LOCAL_TIMER,y)
$(if $(filter y,$(CONFIG_GFLUX_FNET) $(CONFIG_GFLUX_SPDK)),$(error RV64 requires FNET=0 SPDK=0))
$(call flux_set_config_var,RISCV_MPK,$(if $(filter $(flux_input_origins),$(MPK_ORIGIN)),$(if $(call flux_flag_enabled,$(MPK)),y,n),$(if $(filter y,$(CONFIG_GFLUX_RISCV_MPK)),y,n)))
$(call flux_set_config_var,MPK,n)
$(if $(filter $(flux_input_origins),$(RUNC_ORIGIN)),$(if $(filter y,$(CONFIG_GFLUX_RUNC)),$(error RV64 bring-up requires RUNC=0)))
$(call flux_set_config_var,RUNC,n)
$(if $(filter $(flux_input_origins),$(DIRECT_LIBC_ORIGIN)),$(if $(filter-out y,$(CONFIG_GFLUX_DIRECT_LIBC)),$(error RV64 requires DIRECT_LIBC=1)))
$(call flux_set_config_var,DIRECT_LIBC,y)
endef
