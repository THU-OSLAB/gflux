GFLUX_MM ?= shadow
RING2 ?= 0

# The two PKS builds share hardware support, but have different entry ABIs.
mode := $(if $(filter y Y yes YES true TRUE,$(RING2)),1,$(if $(filter n N no NO false FALSE,$(RING2)),0,$(RING2)))
entry-shadow-0 := ring3
entry-shadow-1 := ring2
entry-shadow-pks := ring2
entry-detach-pks := detach
entry := $(entry-$(GFLUX_MM)-$(mode))
ifeq ($(entry),)
$(error unsupported GFLUX_MM=$(GFLUX_MM) RING2=$(RING2) (shadow: 0/1/pks, detach: pks))
endif
module := $(if $(filter detach,$(GFLUX_MM)),gflux_detach,gflux)
gflux-kmod-dir := $(dir $(lastword $(MAKEFILE_LIST)))

KDIR ?= /lib/modules/$(shell uname -r)/build
DEBUG ?=
DEVICE_MODE ?= 666

ccflags-y += -I$(src)/../../../abi/include
ccflags-y += -I$(src) -I$(src)/$(GFLUX_MM)
asflags-y += -I$(src) -I$(src)/$(GFLUX_MM) -I$(src)/../../../abi/include

ifneq ($(DEBUG),)
  KBUILD_CFLAGS += -DDEBUG
endif

obj-m := $(module).o

$(module)-y := symbols.o vcpu.o event.o entry/idt.o entry/syscall.o entry/$(entry).o
ifneq ($(mode),0)
$(module)-y += entry/cr4.o
endif
ifeq ($(mode),pks)
$(module)-y += entry/pks.o
ccflags-y += -DCONFIG_GFLUX_PKS=1
asflags-y += -DCONFIG_GFLUX_PKS=1
endif
include $(gflux-kmod-dir)$(GFLUX_MM)/Build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) PAHOLE=true modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

insmod: rmmod
	sudo insmod $(module).ko
ifeq ($(GFLUX_MM),shadow)
	major=$$(awk '$$2 == "$(module)" {print $$1}' /proc/devices | tail -n1); \
	if [ -z "$$major" ]; then \
	echo "failed to resolve major number for $(module)"; \
	exit 1; \
	fi; \
	sudo mknod /dev/$(module) c $$major 0; \
	sudo chmod $(DEVICE_MODE) /dev/$(module); \
	sudo mknod /dev/$(module)_mm c $$major 1; \
	sudo chmod $(DEVICE_MODE) /dev/$(module)_mm
endif

rmmod:
ifeq ($(GFLUX_MM),shadow)
	sudo rm -f /dev/$(module) /dev/$(module)_mm
endif
	@if [ -d /sys/module/$(module) ]; then sudo rmmod $(module); fi
