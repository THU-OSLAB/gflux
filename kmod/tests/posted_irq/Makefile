# SPDX-License-Identifier: GPL-2.0
# Build in an isolated staging directory with a copy of kmod/compat/.
ccflags-y += -I$(src)/compat
obj-m := posted_owner.o posted_client.o posted_probe.o posted_override.o
posted_owner-y := owner.o compat/posted_irq.o compat/symbols.o
posted_client-y := client.o compat/posted_irq.o compat/symbols.o
posted_probe-y := probe.o compat/symbols.o
posted_override-y := override.o compat/symbols.o
