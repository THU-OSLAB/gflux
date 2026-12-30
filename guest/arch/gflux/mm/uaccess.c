// SPDX-License-Identifier: GPL-2.0
#include <linux/fault-inject-usercopy.h>
#include <linux/futex.h>
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <asm/futex.h>
#include <gflux/layout.h>

struct gflux_user_page {
	spinlock_t *ptl;
	pte_t *ptep;
	unsigned long irqflags;
	void *addr;
};

static void user_page_unlock(struct gflux_user_page *page)
{
	if (page->ptep)
		pte_unmap_unlock(page->ptep, page->ptl);
	else
		spin_unlock(page->ptl);
	rcu_read_unlock();
	local_irq_restore(page->irqflags);
}

/* RCU retains detached tables. The leaf lock excludes COW, unmap and
 * write-protect until the direct-map operation and dirty update are done.
 */
static int user_page_lookup(struct mm_struct *mm, unsigned long addr,
			    bool write, bool nofault, struct gflux_user_page *page)
{
	pgd_t pgd, *pgdp;
	p4d_t p4d, *p4dp;
	pud_t pud, *pudp;
	pmd_t pmd, *pmdp;
	pte_t pte, entry;
	unsigned long phys, offset;

	local_irq_save(page->irqflags);
	rcu_read_lock();
	pgdp = pgd_offset(mm, addr);
	pgd = READ_ONCE(*pgdp);
	if (pgd_none(pgd))
		goto missing;
	p4dp = p4d_offset_lockless(pgdp, pgd, addr);
	p4d = READ_ONCE(*p4dp);
	if (p4d_none(p4d))
		goto missing;
	pudp = pud_offset_lockless(p4dp, p4d, addr);
	pud = READ_ONCE(*pudp);
	if (pud_none(pud))
		goto missing;
	pmdp = pmd_offset_lockless(pudp, pud, addr);
	pmd = pmdp_get_lockless(pmdp);
	if (pmd_leaf(pmd)) {
		page->ptl = pmd_lockptr(mm, pmdp);
		if (nofault) {
			if (!spin_trylock(page->ptl))
				goto missing;
		} else {
			spin_lock(page->ptl);
		}
		pmd = pmdp_get(pmdp);
		if (!pmd_leaf(pmd)) {
			spin_unlock(page->ptl);
			goto missing;
		}
		page->ptep = NULL;
		pte = __pte(pmd_val(pmd));
		offset = addr & ~PMD_MASK;
	} else {
		if (nofault) {
			page->ptep = pte_offset_map_rw_nolock(mm, pmdp, addr, &pmd, &page->ptl);
			if (!page->ptep)
				goto missing;
			if (!spin_trylock(page->ptl)) {
				pte_unmap(page->ptep);
				goto missing;
			}
			if (!pmd_same(pmd, pmdp_get_lockless(pmdp))) {
				pte_unmap_unlock(page->ptep, page->ptl);
				goto missing;
			}
		} else {
			page->ptep = pte_offset_map_lock(mm, pmdp, addr, &page->ptl);
		}
		if (!page->ptep)
			goto missing;
		pte = ptep_get(page->ptep);
		offset = offset_in_page(addr);
	}

	if (!pte_present(pte) || !pte_read(pte) || (write && !pte_write(pte)))
		goto unlock;

	phys = (pte_pfn(pte) << PAGE_SHIFT) + offset;
	if (!virt_addr_valid(__va(phys))) {
		user_page_unlock(page);
		return -EFAULT;
	}
	entry = pte_mkyoung(pte);
	if (write)
		entry = pte_mkdirty(entry);
	if (!pte_same(pte, entry)) {
		if (page->ptep)
			__set_pte(page->ptep, entry);
		else
			set_pmd(pmdp, __pmd(pte_val(entry)));
	}
	page->addr = __va(phys);
	return 1;

unlock:
	user_page_unlock(page);
	return 0;
missing:
	rcu_read_unlock();
	local_irq_restore(page->irqflags);
	return 0;
}

static bool user_page_lock(unsigned long addr, bool write, bool nofault,
			   struct gflux_user_page *page)
{
	struct mm_struct *mm = current->mm;
	unsigned int flags = FAULT_FLAG_DEFAULT | (write ? FAULT_FLAG_WRITE : 0);

	if (!mm || addr < PAGE_SIZE || addr >= GFLUX_PHYS_BASE)
		return false;
	nofault |= faulthandler_disabled();
	for (;;) {
		struct vm_area_struct *vma;
		vm_fault_t fault;
		int ret = user_page_lookup(mm, addr, write, nofault, page);

		if (ret)
			return ret > 0;
		if (nofault || fatal_signal_pending(current))
			return false;
		vma = lock_mm_and_find_vma(mm, addr, NULL);
		if (!vma)
			return false;
		if (!(vma->vm_flags & (write ? VM_WRITE : VM_ACCESS_FLAGS))) {
			mmap_read_unlock(mm);
			return false;
		}
		fault = handle_mm_fault(vma, addr, flags, NULL);
		if (!(fault & (VM_FAULT_RETRY | VM_FAULT_COMPLETED)))
			mmap_read_unlock(mm);
		if (fault & VM_FAULT_ERROR)
			return false;
		if (fault & VM_FAULT_RETRY)
			flags |= FAULT_FLAG_TRIED;
	}
}

static void copy_page_bytes(void *dst, const void *src, unsigned long n)
{
	switch (n) {
	case 1:
		*(u8 *)dst = *(const u8 *)src;
		break;
	case 2:
		put_unaligned(get_unaligned((const u16 *)src), (u16 *)dst);
		break;
	case 4:
		put_unaligned(get_unaligned((const u32 *)src), (u32 *)dst);
		break;
	case 8:
		put_unaligned(get_unaligned((const u64 *)src), (u64 *)dst);
		break;
	default:
		memcpy(dst, src, n);
	}
}

static unsigned long transfer_user(void *kernel, unsigned long user,
				   unsigned long size, bool write)
{
	while (size) {
		struct gflux_user_page page;
		unsigned long n = min(size, PAGE_SIZE - offset_in_page(user));

		if (!user_page_lock(user, write, false, &page))
			break;
		if (!kernel)
			memset(page.addr, 0, n);
		else if (write)
			copy_page_bytes(page.addr, kernel, n);
		else
			copy_page_bytes(kernel, page.addr, n);
		user_page_unlock(&page);
		if (kernel)
			kernel += n;
		user += n;
		size -= n;
	}
	return size;
}

unsigned long raw_copy_from_user(void *dst, const void __user *src, unsigned long size)
{
	if (unlikely(current->thread.host_uaccess))
		return gflux_copy_host(dst, (__force const void *)src, size);
	return transfer_user(dst, (unsigned long)src, size, false);
}
EXPORT_SYMBOL(raw_copy_from_user);

unsigned long raw_copy_to_user(void __user *dst, const void *src, unsigned long size)
{
	return transfer_user((void *)src, (unsigned long)dst, size, true);
}
EXPORT_SYMBOL(raw_copy_to_user);

unsigned long __clear_user(void __user *addr, unsigned long size)
{
	return transfer_user(NULL, (unsigned long)addr, size, true);
}
EXPORT_SYMBOL(__clear_user);

/*
 * Copy or measure a NUL-terminated string across user pages.
 *
 * For application memory, each page is scanned with strnlen() and copied with
 * memcpy() under the leaf PTL; writing an explicit NUL when len < n ensures
 * termination even if a concurrent user thread mutates the page after strnlen.
 * Returns length including NUL (up to @size + 1 if unterminated), or 0 on fault.
 */
static unsigned long user_string(char *dst, unsigned long addr, unsigned long size)
{
	unsigned long done = 0;

	if (unlikely(current->thread.host_uaccess)) {
		while (done < size) {
			unsigned long n = min(size - done,
					      PAGE_SIZE - offset_in_page(addr));
			unsigned long i;

			if (!access_ok((void __user *)addr, n))
				return 0;
			for (i = 0; i < n; i++) {
				char c;

				if (gflux_copy_host(&c, (const char *)addr + i, 1))
					return 0;
				if (dst)
					dst[done + i] = c;
				if (!c)
					return done + i + 1;
			}
			done += n;
			addr += n;
		}
		return size + 1;
	}

	while (done < size) {
		struct gflux_user_page page;
		unsigned long n = min(size - done, PAGE_SIZE - offset_in_page(addr));
		unsigned long len;

		if (!user_page_lock(addr, false, false, &page))
			return 0;
		len = strnlen(page.addr, n);
		if (dst) {
			memcpy(dst + done, page.addr, len);
			if (len < n)
				dst[done + len] = '\0';
		}
		user_page_unlock(&page);
		if (len < n)
			return done + len + 1;
		done += n;
		addr += n;
	}
	return size + 1;
}

long strncpy_from_user(char *dst, const char __user *src, long count)
{
	unsigned long len;

	might_fault();
	if (should_fail_usercopy())
		return -EFAULT;
	if (count <= 0)
		return 0;
	kasan_check_write(dst, count);
	check_object_size(dst, count, false);
	len = user_string(dst, (unsigned long)src, count);
	return len ? len - 1 : -EFAULT;
}
EXPORT_SYMBOL(strncpy_from_user);

long strnlen_user(const char __user *src, long count)
{
	return count > 0 ? user_string(NULL, (unsigned long)src, count) : 0;
}
EXPORT_SYMBOL(strnlen_user);

int arch_futex_atomic_op_inuser(int op, int arg, int *old, u32 __user *addr)
{
	struct gflux_user_page page;
	u32 *word;
	int ret = 0;

	if (!IS_ALIGNED((unsigned long)addr, sizeof(*addr)) ||
	    !user_page_lock((unsigned long)addr, true, true, &page))
		return -EFAULT;
	word = page.addr;
	switch (op) {
	case FUTEX_OP_SET:
		*old = xchg(word, arg);
		break;
	case FUTEX_OP_ADD:
		*old = xadd(word, arg);
		break;
	case FUTEX_OP_OR:
		*old = atomic_fetch_or(arg, (atomic_t *)word);
		break;
	case FUTEX_OP_ANDN:
		*old = atomic_fetch_andnot(arg, (atomic_t *)word);
		break;
	case FUTEX_OP_XOR:
		*old = atomic_fetch_xor(arg, (atomic_t *)word);
		break;
	default:
		ret = -ENOSYS;
	}
	user_page_unlock(&page);
	return ret;
}

int futex_atomic_cmpxchg_inatomic(u32 *prev, u32 __user *addr, u32 old, u32 new)
{
	struct gflux_user_page page;

	if (!IS_ALIGNED((unsigned long)addr, sizeof(*addr)) ||
	    !user_page_lock((unsigned long)addr, true, true, &page))
		return -EFAULT;
	*prev = cmpxchg((u32 *)page.addr, old, new);
	user_page_unlock(&page);
	return 0;
}
