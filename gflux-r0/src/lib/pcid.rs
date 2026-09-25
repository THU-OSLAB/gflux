//! Worker-local PCID replacement policy; hardware invalidation is the caller's
//! responsibility. A handle includes its allocation generation, not just a PFN.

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
    /// and call clear(), including on CPUs currently running private roots.
    pub fn activate_kernel(&mut self, owner: u64, root: u64) -> Activation {
        assert!(owner != 0 && root != 0);
        let next = (owner, root);
        let retain = self.kernel == Some(next);
        self.kernel = Some(next);
        Activation { pcid: 0, retain }
    }

    /// Hardware must invalidate all contexts before this is published.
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
