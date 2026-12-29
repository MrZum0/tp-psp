#pragma once

#include <unordered_map>
#include <unordered_set>

namespace absl {
template <class K, class V, class Hash = std::hash<K>, class Eq = std::equal_to<K>,
          class Alloc = std::allocator<std::pair<const K, V>>>
using flat_hash_map = std::unordered_map<K, V, Hash, Eq, Alloc>;

template <class K, class Hash = std::hash<K>, class Eq = std::equal_to<K>,
          class Alloc = std::allocator<K>>
using flat_hash_set = std::unordered_set<K, Hash, Eq, Alloc>;
} // namespace absl
