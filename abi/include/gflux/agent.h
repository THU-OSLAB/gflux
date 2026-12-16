/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _GFLUX_LINUX_AGENT_H
#define _GFLUX_LINUX_AGENT_H

/*
 * Exec agent channel. The runtime hands the host process a listening
 * SOCK_SEQPACKET socket and names its host descriptor with the guest boot
 * parameter gflux.agent=<fd>. The guest agent opens /dev/gflux-agent once;
 * GFLUX_AGENT_ACCEPT returns one descriptor per accepted host connection,
 * whose read and write calls carry whole records of at most
 * GFLUX_AGENT_MESSAGE_MAX bytes.
 */
#define GFLUX_AGENT_DEVICE "gflux-agent"
#define GFLUX_AGENT_ACCEPT 0x4741
#define GFLUX_AGENT_MESSAGE_MAX 32768

#endif
