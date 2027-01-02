use crate::flatbuffers::unsafe_tools::{VerifiedFlatbufferMemory, fb_vector_to_slice};
use crate::utils::{Hash, ShortHash};
use std::collections::HashMap;

#[cfg(feature = "single-thread")]
pub(crate) type FilterDataContextRef = std::rc::Rc<FilterDataContext>;
#[cfg(not(feature = "single-thread"))]
pub(crate) type FilterDataContextRef = std::sync::Arc<FilterDataContext>;

// Most URL tokens are absent from most lists. A single bit test avoids a
// binary search for those misses. Collisions still go through the exact
// sorted index and never change candidate order or priority.
pub(crate) struct TokenPresence(Box<[u64]>);

impl TokenPresence {
    fn new(keys: &[ShortHash]) -> Self {
        if keys.is_empty() {
            return Self(Box::default());
        }
        // About four bits per key, capped at 64 KiB even for very large lists.
        let words = keys.len().div_ceil(16).next_power_of_two().min(8192);
        let mut bits = vec![0; words];
        for &key in keys {
            bits[(key as usize >> 6) & (words - 1)] |= 1u64 << (key & 63);
        }
        Self(bits.into_boxed_slice())
    }

    #[inline]
    pub(crate) fn may_contain(&self, key: ShortHash) -> bool {
        !self.0.is_empty()
            && self.0[(key as usize >> 6) & (self.0.len() - 1)] & (1u64 << (key & 63)) != 0
    }
}

pub(crate) struct ListTokens {
    pub(crate) patterns: TokenPresence,
    pub(crate) domains: TokenPresence,
}

// The struct is used to store the flatbuffer and supporting data
// for both network filter and cosmetic filters.
// Supposed to be stored via FilterDataContextRef to avoid copying the data.
pub(crate) struct FilterDataContext {
    pub(crate) memory: VerifiedFlatbufferMemory,
    pub(crate) list_tokens: Box<[ListTokens]>,
    pub(crate) unique_domains_hashes_map: HashMap<Hash, u32>,
    pub(crate) debug: bool,
}

impl FilterDataContext {
    pub(crate) fn new(memory: VerifiedFlatbufferMemory) -> FilterDataContextRef {
        // Reconstruct the unique_domains_hashes_map from the flatbuffer data
        let root = memory.root();
        let debug = root.debug();
        let list_tokens = root.network_rules().iter().map(|list| ListTokens {
            patterns: TokenPresence::new(fb_vector_to_slice(list.filter_map_index())),
            domains: TokenPresence::new(fb_vector_to_slice(list.opt_domains_map_index())),
        }).collect();
        let mut unique_domains_hashes_map: HashMap<crate::utils::Hash, u32> = HashMap::new();
        for (index, hash) in root.unique_domains_hashes().iter().enumerate() {
            unique_domains_hashes_map.insert(hash, index as u32);
        }
        FilterDataContextRef::new(Self {
            memory,
            list_tokens,
            unique_domains_hashes_map,
            debug,
        })
    }
}
