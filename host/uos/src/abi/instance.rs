//! host instance identities. Zero belongs to bootstrap execution, not a guest instance.
use core::num::NonZeroU64;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
#[repr(transparent)]
pub struct InstanceId(NonZeroU64);
impl InstanceId {
    pub const fn new(raw: u64) -> Option<Self> {
        match NonZeroU64::new(raw) {
            Some(id) => Some(Self(id)),
            None => None,
        }
    }

    pub fn from_index(index: usize) -> Self {
        Self::new((index as u64).checked_add(1).expect("instance ID overflow")).unwrap()
    }

    pub const fn raw(self) -> u64 {
        self.0.get()
    }

    pub fn index(self) -> usize {
        usize::try_from(self.raw() - 1).expect("instance ID overflow")
    }
}
