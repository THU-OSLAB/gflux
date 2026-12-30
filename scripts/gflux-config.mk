export CROSS_COMPILE := $(CROSS_COMPILE)
export CC := $(CROSS_COMPILE)gcc
export LD := $(CROSS_COMPILE)ld
export AR := $(CROSS_COMPILE)ar

gflux_input_origins := command line environment environment override
gflux_smp_given := $(filter $(gflux_input_origins),$(origin SMP))
gflux_max_cpus_given := $(filter $(gflux_input_origins),$(origin MAX_CPUS))

gflux_flag_enabled = $(if $(filter-out 0 n N no NO false FALSE,$(strip $(1))),y,)
gflux_int_ge = $(strip $(shell [ "$(strip $(1))" -ge "$(2)" ] 2>/dev/null && printf y))

CONFIG_EXPORTS := GFLUX_MAX_CPUS GFLUX_SMP

# Only override CONFIG_GFLUX_SMP / CONFIG_GFLUX_MAX_CPUS when the caller
# explicitly provides SMP or MAX_CPUS; otherwise preserve defconfig / .config.
ifneq ($(gflux_max_cpus_given),)
  ifeq ($(call gflux_int_ge,$(MAX_CPUS),1),)
    $(error invalid MAX_CPUS=$(MAX_CPUS); expected an integer >= 1)
  endif
  ifneq ($(call gflux_int_ge,$(MAX_CPUS),2),)
    ifneq ($(gflux_smp_given),)
      ifeq ($(call gflux_flag_enabled,$(SMP)),)
        $(error MAX_CPUS=$(MAX_CPUS) requires SMP=1)
      endif
    endif
    export CONFIG_GFLUX_SMP := y
    export CONFIG_GFLUX_MAX_CPUS := $(strip $(MAX_CPUS))
  else
    ifneq ($(gflux_smp_given),)
      ifneq ($(call gflux_flag_enabled,$(SMP)),)
        $(error SMP=1 requires MAX_CPUS>1)
      endif
    endif
    export CONFIG_GFLUX_SMP := n
  endif
else ifneq ($(gflux_smp_given),)
  ifneq ($(call gflux_flag_enabled,$(SMP)),)
    export CONFIG_GFLUX_SMP := y
  else
    export CONFIG_GFLUX_SMP := n
  endif
endif

define gflux_kconfig_line
$(if $(strip $(CONFIG_$(1))),$(if $(filter y,$(CONFIG_$(1))),CONFIG_$(1)=y,$(if $(filter n,$(CONFIG_$(1))),# CONFIG_$(1) is not set,CONFIG_$(1)=$(CONFIG_$(1)))),)
endef
