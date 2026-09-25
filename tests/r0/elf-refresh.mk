# Exercise the actual architecture rule with Linux's PHONY vmlinux semantics.
.DEFAULT_GOAL := all
PHONY := all vmlinux FORCE
OBJCOPY := objcopy
include $(srctree)/scripts/Kbuild.include
include $(srctree)/arch/gflux/Makefile
-include .gflux.elf.cmd

.PHONY: $(PHONY)
vmlinux:
	cp "$(FIXTURE)" "$@"
FORCE:
