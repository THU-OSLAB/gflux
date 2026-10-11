//! CPU-local PCID replacement policy; hardware invalidation is the caller's
//! responsibility. A handle includes its allocation generation, not just a PFN.

pub const RESIDENT_USER_TAGS: usize = 8;
pub const RESIDENT_TAGS: usize = RESIDENT_USER_TAGS + 1;
/// Tags 0..8 remain a shared fallback. Each admitted resident can retain
/// its kernel root and eight private roots across local dispatches.
pub fn resident_base(slot: usize) -> Option<u16> {
    let base = slot.checked_add(1)?.checked_mul(RESIDENT_TAGS)?;
    (base + RESIDENT_USER_TAGS < 4096).then_some(base as u16)
}

/// Conservative initial ceiling, not an assumed universal hardware optimum.
pub const ADDRESS_FLUSH_LIMIT: u64 = 16;

/// A range fence is sufficient only with complete preceding mutation history.
/// Generation zero denotes tags invalidated by a shared/full fence.
pub fn invalidation_pages(previous: u64, generation: u64, start: u64, end: u64) -> Option<u64> {
    const PAGE_SIZE: u64 = 4096;
    if previous == 0
        || previous.checked_add(1) != Some(generation)
        || !start.is_multiple_of(PAGE_SIZE)
        || !end.is_multiple_of(PAGE_SIZE)
    {
        return None;
    }
    let pages = end.checked_sub(start)? / PAGE_SIZE;
    (pages != 0 && pages <= ADDRESS_FLUSH_LIMIT).then_some(pages)
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
struct Entry {
    owner: u64,
    handle: u64,
    root: u64,
    generation: u64,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct Activation {
    pub pcid: u16,
    pub retain: bool,
}

pub struct PcidCache<const N: usize> {
    entries: [Option<Entry>; N],
    victim: usize,
    kernel: Option<(u64, u64)>,
}

impl<const N: usize> PcidCache<N> {
    pub const fn new() -> Self {
        assert!(N > 0 && N < 4096);
        Self {
            entries: [None; N],
            victim: 0,
            kernel: None,
        }
    }

    /// Call with the address-space lifetime/generation lock held, then load
    /// CR3 before releasing that lock. User roots never consume PCID zero.
    pub fn activate(&mut self, owner: u64, handle: u64, root: u64, generation: u64) -> Activation {
        assert!(owner != 0 && handle != 0 && root != 0 && generation != 0);
        let next = Entry {
            owner,
            handle,
            root,
            generation,
        };
        if let Some(index) = self.entries.iter().position(|entry| {
            entry.is_some_and(|entry| {
                entry.owner == owner && entry.handle == handle && entry.root == root
            })
        }) {
            let retain = self.entries[index] == Some(next);
            self.entries[index] = Some(next);
            return Activation {
                pcid: (index + 1) as u16,
                retain,
            };
        }
        let index = self.victim;
        self.victim = (index + 1) % N;
        self.entries[index] = Some(next);
        Activation {
            pcid: (index + 1) as u16,
            retain: false,
        }
    }

    /// PCID zero belongs to the permanent kernel root, never a recyclable
    /// user capability. Adoption/owner changes require a flushing first bind.
    /// Every shared kernel mapping fence must invalidate hardware contexts
    /// and call invalidate_all(), including on CPUs running private roots.
    pub fn activate_kernel(&mut self, owner: u64, root: u64) -> Activation {
        assert!(owner != 0 && root != 0);
        let next = (owner, root);
        let retain = self.kernel == Some(next);
        self.kernel = Some(next);
        Activation { pcid: 0, retain }
    }

    /// Hardware has invalidated every tag. Retain tag identities: the current
    /// CR3 can refill translations without a new activation. Generation zero
    /// forbids a no-flush bind until that tag is fenced or activated again.
    pub fn invalidate_all(&mut self) {
        for entry in self.entries.iter_mut().flatten() {
            entry.generation = 0;
        }
        self.kernel = None;
    }

    /// Image leaves are common to this owner's kernel and application roots.
    /// Their virtual addresses never migrate between owners or tags.
    pub fn image_changed(&self, owner: u64, mut flush: impl FnMut(u16)) {
        flush(0);
        for (index, entry) in self.entries.iter().enumerate() {
            if entry.is_some_and(|entry| entry.owner == owner) {
                flush(index as u16 + 1);
            }
        }
    }

    /// Locate this CPU's tag, invalidate it, then publish the observed epoch.
    /// `flush` must invalidate the required hardware translations before it
    /// returns. The address-space lifetime lock and local IRQ exclusion span
    /// this operation; another CPU's numeric PCID is never used here.
    pub fn fence(
        &mut self,
        owner: u64,
        handle: u64,
        root: u64,
        generation: u64,
        flush: impl FnOnce(u16, u64),
    ) -> bool {
        assert!(owner != 0 && handle != 0 && root != 0 && generation != 0);
        for (index, entry) in self.entries.iter_mut().enumerate() {
            if let Some(entry) = entry
                && entry.owner == owner
                && entry.handle == handle
                && entry.root == root
            {
                flush((index + 1) as u16, entry.generation);
                entry.generation = generation;
                return true;
            }
        }
        false
    }

    /// Revoke every cached root in this namespace. Kernel tag zero can refill
    /// after a previous fence even when its cached identity was invalidated.
    pub fn invalidate_namespace(&mut self, mut flush: impl FnMut(u16)) {
        flush(0);
        for (index, entry) in self.entries.iter().enumerate() {
            if entry.is_some() {
                flush((index + 1) as u16);
            }
        }
        self.invalidate_all();
    }

    /// Discard identities when initializing/resetting this CPU's cache.
    pub fn clear(&mut self) {
        self.entries.fill(None);
        self.victim = 0;
        self.kernel = None;
    }
}

impl<const N: usize> Default for PcidCache<N> {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn image_fence_visits_only_owner_tags_without_evicting_them() {
        let mut cache = PcidCache::<4>::new();
        cache.activate_kernel(1, 0x1000);
        cache.activate(1, 11, 0x2000, 1);
        cache.activate(2, 21, 0x3000, 1);
        cache.activate(1, 12, 0x4000, 1);
        let mut tags = Vec::new();
        cache.image_changed(1, |tag| tags.push(tag));
        assert_eq!(tags, vec![0, 1, 3]);
        assert!(cache.activate(1, 11, 0x2000, 1).retain);
        assert!(cache.activate(2, 21, 0x3000, 1).retain);
    }

    #[test]
    fn resident_namespaces_are_disjoint_and_exhaustion_uses_fallback() {
        let mut previous = RESIDENT_USER_TAGS as u16;
        for slot in 0..454 {
            let base = resident_base(slot).unwrap();
            assert!(base > previous);
            previous = base + RESIDENT_USER_TAGS as u16;
            assert!(previous < 4096);
        }
        assert_eq!(resident_base(454), None);
        assert_eq!(resident_base(usize::MAX), None);
    }

    #[test]
    fn namespace_fence_includes_refilled_kernel_tag_and_retains_user_identities() {
        let mut cache = PcidCache::<8>::new();
        cache.activate_kernel(1, 0x1000);
        cache.activate(1, 3, 0x2000, 1);
        cache.invalidate_all();
        let mut tags = [99; 2];
        let mut at = 0;
        cache.invalidate_namespace(|tag| {
            tags[at] = tag;
            at += 1;
        });
        assert_eq!(tags, [0, 1]);
        assert!(!cache.activate_kernel(1, 0x1000).retain);
        assert!(!cache.activate(1, 3, 0x2000, 1).retain);
    }

    #[test]
    fn range_fences_require_complete_history_and_bounded_aligned_pages() {
        assert_eq!(invalidation_pages(1, 2, 0x1000, 0x2000), Some(1));
        assert_eq!(invalidation_pages(1, 2, 0, 16 * 4096), Some(16));
        for (old, new, start, end) in [
            (0, 1, 0, 4096),
            (1, 3, 0, 4096),
            (2, 2, 0, 4096),
            (u64::MAX, 0, 0, 4096),
            (1, 2, 0, 17 * 4096),
            (1, 2, 0, 0),
            (1, 2, 4096, 0),
            (1, 2, 1, 4096),
            (1, 2, 0, 4097),
        ] {
            assert_eq!(invalidation_pages(old, new, start, end), None);
        }
    }

    #[test]
    fn fence_uses_local_identity_and_preserves_unrelated_tags() {
        let mut first = PcidCache::<2>::new();
        let mut second = PcidCache::<2>::new();
        first.activate(1, 10, 0x1000, 1);
        first.activate(1, 20, 0x2000, 1);
        second.activate(1, 20, 0x2000, 1);
        second.activate(1, 10, 0x1000, 1);
        assert!(first.fence(1, 10, 0x1000, 2, |tag, old| assert_eq!((tag, old), (1, 1))));
        assert!(second.fence(1, 10, 0x1000, 2, |tag, old| assert_eq!((tag, old), (2, 1))));
        assert!(first.activate(1, 20, 0x2000, 1).retain);
        assert!(first.activate(1, 10, 0x1000, 2).retain);
        assert!(!first.fence(2, 10, 0x1000, 3, |_, _| panic!("wrong owner")));
        assert!(!first.fence(1, 10, 0x3000, 3, |_, _| panic!("wrong root")));
        assert!(!first.fence(1, 30, 0x1000, 3, |_, _| panic!("reused handle")));
    }

    #[test]
    fn global_flush_retains_current_tag_identity_but_not_validity() {
        let mut cache = PcidCache::<2>::new();
        cache.activate_kernel(1, 0x3000);
        cache.activate(1, 10, 0x1000, 1);
        cache.activate(1, 20, 0x2000, 1);
        cache.invalidate_all();
        assert!(cache.fence(1, 10, 0x1000, 2, |tag, old| assert_eq!((tag, old), (1, 0))));
        assert!(cache.activate(1, 10, 0x1000, 2).retain);
        assert!(!cache.activate(1, 20, 0x2000, 1).retain);
        assert!(!cache.activate_kernel(1, 0x3000).retain);
    }

    #[test]
    fn kernel_tag_survives_user_switches_but_not_adoption_or_fences() {
        let mut cache = PcidCache::<1>::new();
        assert_eq!(
            cache.activate_kernel(1, 0x1000),
            Activation {
                pcid: 0,
                retain: false
            }
        );
        assert!(!cache.activate(1, 1, 0x2000, 1).retain);
        assert_eq!(
            cache.activate_kernel(1, 0x1000),
            Activation {
                pcid: 0,
                retain: true
            }
        );
        assert!(cache.activate(1, 1, 0x2000, 1).retain);
        // Neither user-tag eviction nor user-generation changes reuse tag 0.
        assert!(!cache.activate(1, 2, 0x3000, 2).retain);
        assert!(cache.activate_kernel(1, 0x1000).retain);
        assert!(!cache.activate_kernel(1, 0x4000).retain);
        assert!(!cache.activate_kernel(2, 0x4000).retain);
        assert!(cache.activate_kernel(2, 0x4000).retain);
        cache.clear();
        assert!(!cache.activate_kernel(2, 0x4000).retain);
        assert!(!cache.activate(1, 2, 0x3000, 2).retain);
    }

    #[test]
    fn inactive_generation_and_handle_reuse_require_flush() {
        let mut cache = PcidCache::<2>::new();
        let a = cache.activate(1, 0x10001, 0x1000, 1);
        assert!(!a.retain);
        assert!(!cache.activate(1, 0x10002, 0x2000, 1).retain);
        assert_eq!(
            cache.activate(1, 0x10001, 0x1000, 1),
            Activation { retain: true, ..a }
        );
        assert!(!cache.activate(1, 0x10001, 0x1000, 2).retain);
        assert!(cache.activate(1, 0x10001, 0x1000, 2).retain);
        // Same PFN after destruction, but a new capability generation.
        assert!(!cache.activate(1, 0x20001, 0x1000, 2).retain);
        assert!(!cache.activate(2, 0x20001, 0x1000, 2).retain);
    }

    #[test]
    fn eviction_and_shared_kernel_fence_require_flush() {
        let mut cache = PcidCache::<2>::new();
        assert_eq!(cache.activate(1, 1, 0x1000, 1).pcid, 1);
        assert_eq!(cache.activate(1, 2, 0x2000, 1).pcid, 2);
        assert_eq!(
            cache.activate(1, 3, 0x3000, 1),
            Activation {
                pcid: 1,
                retain: false
            }
        );
        assert!(!cache.activate(1, 1, 0x1000, 1).retain);
        assert!(cache.activate(1, 1, 0x1000, 1).retain);
        cache.clear();
        assert!(!cache.activate(1, 1, 0x1000, 1).retain);
    }
}
