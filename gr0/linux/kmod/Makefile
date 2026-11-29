module := flux
flux-kmod-dir := $(dir $(lastword $(MAKEFILE_LIST)))
include $(flux-kmod-dir)../../../scripts/flux-arch.mk

KDIR ?= /lib/modules/$(shell uname -r)/build
DEBUG ?=
DEVICE_MODE ?= 666

ccflags-y += -I$(src)/../../../include
ccflags-y += -I$(src) -I$(src)/arch/$(FLUX_ARCH)
# The ftrace bypass identifies original calls by their module return address.
ccflags-y += -fno-optimize-sibling-calls

ifneq ($(DEBUG),)
  KBUILD_CFLAGS += -DDEBUG
endif

obj-m := $(module).o

$(module)-y := main.o worker_irq.o compat/symbols.o \
	mm/context.o mm/app_view.o mm/fork.o mm/fork_stats.o mm/maps.o mm/hooks.o mm/symbols.o \
	mm/reservation.o mm/alias.o mm/core.o mm/elastic.o

include $(flux-kmod-dir)arch/$(FLUX_ARCH)/Build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) PAHOLE=true modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

insmod: rmmod
	sudo insmod $(module).ko
	major=$$(awk '$$2 == "$(module)" {print $$1}' /proc/devices | tail -n1); \
	if [ -z "$$major" ]; then \
	echo "failed to resolve major number for $(module)"; \
	exit 1; \
	fi; \
	sudo mknod /dev/$(module) c $$major 0; \
	sudo chmod $(DEVICE_MODE) /dev/$(module); \
	sudo mknod /dev/$(module)_uintr c $$major 1; \
	sudo chmod $(DEVICE_MODE) /dev/$(module)_uintr; \
	sudo mknod /dev/$(module)_mm c $$major 2; \
	sudo chmod $(DEVICE_MODE) /dev/$(module)_mm


rmmod:
	sudo rm -f /dev/$(module) /dev/$(module)_uintr /dev/$(module)_mm
	@if [ -d /sys/module/$(module) ]; then sudo rmmod $(module); fi
