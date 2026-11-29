SMP_ORIGIN := $(origin SMP)
RUNC_ORIGIN := $(origin RUNC)
MAX_CPUS_ORIGIN := $(origin MAX_CPUS)
gflux_input_origins := command line environment environment override

define gflux_set_config_var
$(eval CONFIG_GFLUX_$(1) := $(2))
$(eval export CONFIG_GFLUX_$(1))
endef

define gflux_flag_enabled
$(if $(filter-out 0 n N no NO false FALSE,$(strip $(1))),y,)
endef

define gflux_int_gt_one
$(strip $(shell [ "$(strip $(1))" -gt 1 ] 2>/dev/null && printf y))
endef

define gflux_find_include
    $(eval include_paths := $(shell $(CC) -E -Wp,-v -xc /dev/null 2>&1 | grep '^ '))
    $(foreach f,$(include_paths),$(wildcard $(f)/$(1)))
endef

define gflux_configure_gnu
    export CROSS_COMPILE := $(CROSS_COMPILE)
    export CC := $(CROSS_COMPILE)gcc
    export LD := $(CROSS_COMPILE)ld
    export AR := $(CROSS_COMPILE)ar
    $(eval LD := $(CROSS_COMPILE)ld)
    $(eval CC := $(CROSS_COMPILE)gcc)
    $(eval LD_FMT := $(shell $(LD) -r -print-output-format))
endef

define gflux_llvm_target_to_ld_fmt
    $(if $(filter $(CROSS_COMPILE),x86_64-linux-gnu),elf64-x86-64,\
        $(error Unsupported LLVM target $(CROSS_COMPILE)))
endef

define gflux_configure_llvm
    $(eval LLVM_PREFIX := $(if $(filter %/,$(LLVM)),$(LLVM)))
    $(eval LLVM_SUFFIX := $(if $(filter -%,$(LLVM)),$(LLVM)))
    export CLANG_TARGET_FLAGS_lkl := $(CROSS_COMPILE)
    export CC := $(LLVM_PREFIX)clang$(LLVM_SUFFIX)
    export CXX := $(LLVM_PREFIX)clang++$(LLVM_SUFFIX)
    export LD := $(LLVM_PREFIX)ld.lld$(LLVM_SUFFIX)
    export AR := $(LLVM_PREFIX)llvm-ar$(LLVM_SUFFIX)
    $(eval LD := $(LLVM_PREFIX)ld.lld$(LLVM_SUFFIX))
    $(eval CC := $(LLVM_PREFIX)clang$(LLVM_SUFFIX))
    $(eval LD_FMT := $(call gflux_llvm_target_to_ld_fmt))
endef

define gflux_apply_build_config
	$(if $(LLVM),$(call gflux_configure_llvm),$(call gflux_configure_gnu))
    $(if $(filter $(gflux_input_origins),$(MAX_CPUS_ORIGIN)),\
        $(call gflux_set_config_var,MAX_CPUS,$(MAX_CPUS)),\
        $(if $(strip $(CONFIG_GFLUX_MAX_CPUS)),,$(call gflux_set_config_var,MAX_CPUS,1)))
    $(if $(call gflux_int_gt_one,$(CONFIG_GFLUX_MAX_CPUS)),\
        $(if $(filter $(gflux_input_origins),$(SMP_ORIGIN)),\
            $(if $(call gflux_flag_enabled,$(SMP)),$(call gflux_set_config_var,SMP,y),\
                $(error MAX_CPUS=$(CONFIG_GFLUX_MAX_CPUS) requires SMP=1)),\
            $(error MAX_CPUS=$(CONFIG_GFLUX_MAX_CPUS) requires SMP=1)),\
        $(if $(filter $(gflux_input_origins),$(SMP_ORIGIN)),\
            $(if $(call gflux_flag_enabled,$(SMP)),$(error SMP=1 requires MAX_CPUS>1),\
                $(call gflux_set_config_var,SMP,n)),\
            $(call gflux_set_config_var,SMP,n)))
    $(if $(filter $(gflux_input_origins),$(RUNC_ORIGIN)),\
        $(if $(call gflux_flag_enabled,$(RUNC)),$(call gflux_set_config_var,RUNC,y),$(call gflux_set_config_var,RUNC,n)),\
        $(if $(strip $(CONFIG_GFLUX_RUNC)),,$(call gflux_set_config_var,RUNC,y)))
	$(call gflux_arch_configure)
    $(eval EXEC_FMT := $(shell echo $(LD_FMT) | cut -d "-" -f1))

    $(call gflux_host_configure)
endef

CONFIG_EXPORTS := LOCAL_TIMER MAX_CPUS SMP RUNC POSIX JSMN

define gflux_reset_exported_config
$(foreach name,$(CONFIG_EXPORTS),$(eval undefine CONFIG_GFLUX_$(name)))
endef

define gflux_autoconf_line
$(if $(filter y,$(CONFIG_GFLUX_$(1))),#define CONFIG_GFLUX_$(1) 1,$(if $(filter n,$(CONFIG_GFLUX_$(1))),,#define CONFIG_GFLUX_$(1) $(CONFIG_GFLUX_$(1))))
endef

define gflux_kconfig_line
$(if $(and $(filter MAX_CPUS,$(1)),$(filter-out y,$(CONFIG_GFLUX_SMP))),,$(if $(filter y,$(CONFIG_GFLUX_$(1))),CONFIG_GFLUX_$(1)=y,$(if $(filter n,$(CONFIG_GFLUX_$(1))),# CONFIG_GFLUX_$(1) is not set,CONFIG_GFLUX_$(1)=$(CONFIG_GFLUX_$(1)))))
endef

define gflux_emit_config
$(file >$(AUTOCONF_H),)
$(file >$(GFLUX_CONFIG),)
$(foreach name,$(CONFIG_EXPORTS),\
  $(if $(strip $(CONFIG_GFLUX_$(name))),\
    $(if $(call gflux_autoconf_line,$(name)),$(file >>$(AUTOCONF_H),$(call gflux_autoconf_line,$(name))))\
    $(if $(call gflux_kconfig_line,$(name)),$(file >>$(GFLUX_CONFIG),$(call gflux_kconfig_line,$(name))))\
  )\
)
endef
