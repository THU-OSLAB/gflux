module := gflux
gflux-kmod-dir := $(dir $(lastword $(MAKEFILE_LIST)))

KDIR ?= /lib/modules/$(shell uname -r)/build
DEBUG ?=
DEVICE_MODE ?= 666

ccflags-y += -I$(src)/../../../abi/include
ccflags-y += -I$(src) -I$(src)/arch/x86
asflags-y += -I$(src)/../../../abi/include

ifneq ($(DEBUG),)
  KBUILD_CFLAGS += -DDEBUG
endif

obj-m := $(module).o

$(module)-y := chardev.o symbols.o switcher.o switcher_entry.o \
	mm/context.o mm/aspace.o mm/shadow.o mm/vmalloc.o mm/host_event.o

include $(gflux-kmod-dir)arch/x86/Build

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
	sudo mknod /dev/$(module)_mm c $$major 1; \
	sudo chmod $(DEVICE_MODE) /dev/$(module)_mm


rmmod:
	sudo rm -f /dev/$(module) /dev/$(module)_mm
	@if [ -d /sys/module/$(module) ]; then sudo rmmod $(module); fi
