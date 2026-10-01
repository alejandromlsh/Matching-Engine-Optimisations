#pragma once

// std::map behind the same interface as TickLadder. The optimised book can be
// built with either ladder; tests use this one as the reference for TickLadder,
// and bench_latency measures both.

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <type_traits>

#include "common/types.hpp"
#include "memory/slab_pool.hpp"

namespace me {

template <Side S>
class StdMapLadder {
 public:
  using Index = std::uint32_t;

  [[nodiscard]] bool empty() const noexcept { return levels_.empty(); }

  [[nodiscard]] std::size_t size() const noexcept { return levels_.size(); }

  // Precondition for the next three: !empty().
  [[nodiscard]] Price best_price() const noexcept { return levels_.begin()->first; }

  [[nodiscard]] Index best_level() const noexcept { return levels_.begin()->second; }

  void erase_best() noexcept { levels_.erase(levels_.begin()); }

  [[nodiscard]] Index find(Price price) const noexcept {
    const auto it = levels_.find(price);
    return it == levels_.end() ? kInvalidIndex : it->second;
  }

  void insert(Price price, Index level) {
    [[maybe_unused]] const bool inserted = levels_.emplace(price, level).second;
    assert(inserted && "insert: level already present");
  }

  void erase(Price price) noexcept {
    [[maybe_unused]] const std::size_t erased = levels_.erase(price);
    assert(erased == 1 && "erase: no level at this price");
  }

 private:
  using Compare = std::conditional_t<S == Side::Buy, std::greater<Price>, std::less<Price>>;
  std::map<Price, Index, Compare> levels_;  // best first
};

}  // namespace me
