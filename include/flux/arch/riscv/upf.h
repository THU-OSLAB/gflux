/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _FLUX_RISCV_UPF_H
#define _FLUX_RISCV_UPF_H

/*
 * Protected operations on native Sv39 leaf words, not Flux's current software
 * PTE encoding. The caller must hold the mm/page writer ownership, retain the
 * resource and complete TLB invalidation before reuse. These helpers do not
 * register another trap receiver, touch TP/USCRATCH or issue host calls.
 * Clear and A/D updates require the advertised UPF_FEATURE_LEAF_MM capability.
  */
#define FLUX_UPF_OPCODE 0x0b
#define FLUX_UPF_UPDATE_FUNCT3 1
#define FLUX_UPF_HW_PROTOCOL 5U
#define FLUX_UPF_PHYS_FUNCT7 0
#define FLUX_UPF_PERM_FUNCT7 1
#define FLUX_UPF_TLB_FUNCT3 0
#define FLUX_UPF_FLUSH_FUNCT7 0x09
#define FLUX_UPF_SYNC_FUNCT7 0x0a

#define FLUX_UPF_PAGE_SHIFT 12U
#define FLUX_UPF_PT_INDEX_BITS 9U
#define FLUX_UPF_PT_LEVELS 3U
#define FLUX_UPF_PTE_BYTES 8U
#define FLUX_UPF_PPN_SHIFT 10U
#define FLUX_UPF_PPN_BITS 44U
#define FLUX_UPF_PPN_MASK \
	(((1UL << FLUX_UPF_PPN_BITS) - 1) << FLUX_UPF_PPN_SHIFT)
/* Hardware address-value selector: zero means every VA of the current ASID. */
#define FLUX_UPF_FLUSH_ALL 0UL
#define FLUX_UPF_MAXWRITE (1UL << 57)
#define FLUX_UPF_MAXEXEC (1UL << 58)
#define FLUX_UPF_PERM_PRESENT 0x001UL
#define FLUX_UPF_PERM_WRITE 0x004UL
#define FLUX_UPF_PERM_EXEC 0x008UL
#define FLUX_UPF_PERM_FAULT 0x200UL
#define FLUX_UPF_PERM_UNBIND 0x002UL
#define FLUX_UPF_PERM_ACCESSED 0x040UL
#define FLUX_UPF_PERM_DIRTY 0x080UL
#define FLUX_UPF_PERM_UPDATE_AD 0x100UL
#define FLUX_UPF_PERM_UPDATE_KEY 0x010UL
#define FLUX_UPF_PERM_KEY_SHIFT 10U
#define FLUX_UPF_PKEY_SHIFT 59U
#define FLUX_UPF_PKEY_BITS 2U
#define FLUX_UPF_PKEY_MASK \
	(((1UL << FLUX_UPF_PKEY_BITS) - 1) << FLUX_UPF_PKEY_SHIFT)
#define FLUX_UPF_PERM_KEY_MASK \
	(((1UL << FLUX_UPF_PKEY_BITS) - 1) << FLUX_UPF_PERM_KEY_SHIFT)
#define FLUX_UPF_PERM_MASK                                                  \
	(FLUX_UPF_PERM_PRESENT | FLUX_UPF_PERM_WRITE | FLUX_UPF_PERM_EXEC | \
	 FLUX_UPF_PERM_FAULT)

enum flux_upf_status {
	FLUX_UPF_OK = 0,
	FLUX_UPF_DENIED = 2,
	FLUX_UPF_RETRY = 3,
};

static inline enum flux_upf_status
flux_upf_leaf_perm(const volatile unsigned long *pte, unsigned long operand)
{
	unsigned long status;

	asm volatile(".insn r %3,%4,%5,%0,%1,%2"
		     : "=r"(status)
		     : "r"(pte), "r"(operand), "i"(FLUX_UPF_OPCODE),
		       "i"(FLUX_UPF_UPDATE_FUNCT3), "i"(FLUX_UPF_PERM_FUNCT7)
		     : "memory");
	return status;
}

static inline enum flux_upf_status
flux_upf_leaf_bind(const volatile unsigned long *pte,
		   const void *source)
{
	unsigned long status;

	asm volatile(".insn r %3,%4,%5,%0,%1,%2"
		     : "=r"(status)
		     : "r"(pte), "r"(source), "i"(FLUX_UPF_OPCODE),
		       "i"(FLUX_UPF_UPDATE_FUNCT3),
		       "i"(FLUX_UPF_PHYS_FUNCT7)
		     : "memory");
	return status;
}

static inline enum flux_upf_status
flux_upf_leaf_clear(const volatile unsigned long *pte)
{
	return flux_upf_leaf_perm(pte, FLUX_UPF_PERM_UNBIND);
}

static inline enum flux_upf_status
flux_upf_leaf_access(const volatile unsigned long *pte, unsigned long perm,
		     int accessed, int dirty)
{
	/* Do not silently strip a malformed operand into a valid permission. */
	if (perm & ~FLUX_UPF_PERM_MASK)
		return FLUX_UPF_DENIED;
	return flux_upf_leaf_perm(
		pte, perm | FLUX_UPF_PERM_UPDATE_AD |
			     (accessed ? FLUX_UPF_PERM_ACCESSED : 0) |
			     (dirty ? FLUX_UPF_PERM_DIRTY : 0));
}

static inline int flux_upf_leaf_none(unsigned long pte)
{
	/* F is persistent delegation metadata, not a Linux mapping or swap bit. */
	return !(pte & (FLUX_UPF_PPN_MASK | FLUX_UPF_PERM_PRESENT |
			FLUX_UPF_PERM_WRITE | FLUX_UPF_PERM_EXEC));
}

static inline void flux_upf_local_flush(unsigned long address)
{
	asm volatile(".insn r %1,%2,%3,x0,%0,x0"
		     :
		     : "r"(address), "i"(FLUX_UPF_OPCODE),
		       "i"(FLUX_UPF_TLB_FUNCT3), "i"(FLUX_UPF_FLUSH_FUNCT7)
		     : "memory");
}

static inline unsigned long flux_upf_remote_flush(unsigned long address,
						  unsigned long hart_mask)
{
	unsigned long ticket;

	asm volatile(".insn r %3,%4,%5,%0,%1,%2"
		     : "=r"(ticket)
		     : "r"(address), "r"(hart_mask), "i"(FLUX_UPF_OPCODE),
		       "i"(FLUX_UPF_TLB_FUNCT3), "i"(FLUX_UPF_FLUSH_FUNCT7)
		     : "memory");
	return ticket;
}

static inline void flux_upf_wait_flush(unsigned long ticket)
{
	asm volatile(".insn r %1,%2,%3,x0,%0,x0"
		     :
		     : "r"(ticket), "i"(FLUX_UPF_OPCODE),
		       "i"(FLUX_UPF_TLB_FUNCT3), "i"(FLUX_UPF_SYNC_FUNCT7)
		     : "memory");
}

static inline unsigned long flux_upf_leaf_pfn(unsigned long pte)
{
	return (pte & FLUX_UPF_PPN_MASK) >> FLUX_UPF_PPN_SHIFT;
}

#endif
