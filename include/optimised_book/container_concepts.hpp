#pragma once

// The two containers OptimisedOrderBook is built from, as concepts. Each has a
// fast default and a standard-library reference behind the same interface:
//   OrderIndexMap: FlatHashMap (default) and StdHashMap (std::unordered_map)
//   PriceLadder:   TickLadder (default) and StdMapLadder (std::map)

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "common/types.hpp"

namespace me {

// What the book needs from its order index (order id -> node index). Satisfied
// by FlatHashMap (the default) and by StdHashMap (std::unordered_map; the tests
// check at compile time that it satisfies the concept).
template <typename M>
concept OrderIndexMap = requires(M map, const M cmap, OrderId id, std::uint32_t idx) {
  requires std::constructible_from<M, std::size_t>;  // capacity in keys
  { map.insert_unique(id, idx) } -> std::same_as<bool>;
  { map.erase(id) } -> std::same_as<bool>;
  { map.take(id) } -> std::same_as<std::optional<std::uint32_t>>;
  { cmap.contains(id) } -> std::same_as<bool>;
  { cmap.size() } -> std::same_as<std::size_t>;
};

// What the book needs from a price ladder (one side: price -> level index,
// best price first). Satisfied by TickLadder (the default) and by StdMapLadder
// (std::map, used as the reference in tests and benchmarks).
template <typename L>
concept PriceLadder = requires(L ladder, const L cladder, Price price, std::uint32_t level) {
  requires std::default_initializable<L>;
  { cladder.empty() } -> std::same_as<bool>;
  { cladder.best_price() } -> std::same_as<Price>;          // precondition: !empty()
  { cladder.best_level() } -> std::same_as<std::uint32_t>;  // precondition: !empty()
  { cladder.find(price) } -> std::same_as<std::uint32_t>;   // kInvalidIndex if absent
  ladder.insert(price, level);                              // precondition: absent
  ladder.erase(price);                                      // precondition: present
  ladder.erase_best();                                      // precondition: !empty()
};

}  // namespace me
