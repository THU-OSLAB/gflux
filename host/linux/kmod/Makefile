KDIR ?= /lib/modules/$(shell uname -r)/build
DEBUG ?=

ccflags-y += -I$(src) -I$(src)/../../../abi/include
asflags-y += $(ccflags-y)

ifneq ($(DEBUG),)
  KBUILD_CFLAGS += -DDEBUG
endif

obj-m := gflux.o
gflux-y := chardev.o context.o aspace.o pgtable.o vmalloc.o \
	   symbols.o vcpu.o event.o switcher.o entry/idt.o entry/syscall.o entry/switch.o

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) PAHOLE=true modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

insmod: rmmod
	sudo insmod gflux.ko

rmmod:
	@if [ -d /sys/module/gflux ]; then sudo rmmod gflux; fi
