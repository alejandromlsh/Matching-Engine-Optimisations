#pragma once

// Price ladder for one side of the book: price -> price-level index, with the
// best price always at hand.
//
// Prices are integers (units of 1 / kPriceScale), so the level at a price is
// found by arithmetic instead of a search. The ladder covers a window of
// kSlots consecutive prices starting at base_:
//
//   slots_[price - base_]   level index at that price, or kInvalidIndex
//
// Next to the array, a three-level bitmap records which slots hold a level:
//
//   bits0_   1 bit per slot            (2^20 bits = 16,384 words, 128 KiB)
//   bits1_   1 bit per bits0_ word     (2^14 bits = 256 words)   "word has a level"
//   bits2_   1 bit per bits1_ word     (2^8 bits  = 4 words)
//
// Slot s has its bit at word s / 64, bit s % 64. Finding the next level after
// the best one is removed is a search for the next set bit: std::countr_zero /
// std::countl_zero on one word checks 64 slots at once, and the summary levels
// skip empty words 64 (bits1_) or 4,096 (bits2_) at a time. Every operation is
// therefore O(1): at most a few word reads, whatever the gap between levels.
//
// The window is placed when the first price arrives, centred on it, and then
// stays fixed: 2^20 units of 0.0001 cover +/- 52.4 currency units around the
// first price. Prices outside the window go to a small std::map (fallback_),
// so any price the parser accepts is still handled correctly; the best price
// is then the better of the window's best and the fallback's best.
//
// Memory: 4 MiB for the slot array plus 130 KiB of bitmaps, allocated and
// written once in the constructor (so no page faults on the hot path).

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <type_traits>

#include "common/types.hpp"
#include "memory/huge_page_array.hpp"
#include "memory/slab_pool.hpp"

namespace me {

// Side::Buy: best = highest price. Side::Sell: best = lowest price.
template <Side S>
class TickLadder {
 public:
  using Index = std::uint32_t;

  static constexpr unsigned kSlotBits = 20;
  static constexpr std::size_t kSlots = std::size_t{1} << kSlotBits;  // prices in the window

  TickLadder()
      : slots_{kSlots, HugePageArray<Index>::Initialisation::Default},
        bits0_{std::make_unique<std::uint64_t[]>(kWords0)} {
    std::fill_n(slots_.data(), kSlots, kInvalidIndex);
  }

  TickLadder(const TickLadder&) = delete;
  TickLadder& operator=(const TickLadder&) = delete;
  TickLadder(TickLadder&&) = delete;
  TickLadder& operator=(TickLadder&&) = delete;
  ~TickLadder() = default;

  [[nodiscard]] bool empty() const noexcept { return in_window_ == 0 && fallback_.empty(); }

  [[nodiscard]] std::size_t size() const noexcept { return in_window_ + fallback_.size(); }

  // Precondition for the next three: !empty().
  [[nodiscard]] Price best_price() const noexcept {
    return best_is_in_window() ? base_ + static_cast<Price>(best_slot_) : fallback_.begin()->first;
  }

  [[nodiscard]] Index best_level() const noexcept {
    return best_is_in_window() ? slots_[best_slot_] : fallback_.begin()->second;
  }

  void erase_best() noexcept {
    if (best_is_in_window()) {
      remove_slot(best_slot_);
    } else {
      fallback_.erase(fallback_.begin());
    }
  }

  // Level index at price, or kInvalidIndex if there is no level there.
  [[nodiscard]] Index find(Price price) const noexcept {
    std::size_t slot = 0;
    if (slot_of(price, slot)) {
      return slots_[slot];
    }
    const auto it = fallback_.find(price);
    return it == fallback_.end() ? kInvalidIndex : it->second;
  }

  // Precondition: no level at price yet. The first insert places the window.
  void insert(Price price, Index level) {
    if (!has_base_) {
      base_ = price - static_cast<Price>(kSlots / 2);
      has_base_ = true;
    }
    std::size_t slot = 0;
    if (!slot_of(price, slot)) {
      fallback_.emplace(price, level);  // cold path: price outside the window
      return;
    }
    assert(slots_[slot] == kInvalidIndex && "insert: level already present");
    slots_[slot] = level;
    set_bit(slot);
    if (in_window_ == 0 || is_better_slot(slot, best_slot_)) {
      best_slot_ = slot;
    }
    ++in_window_;
  }

  // Precondition: a level exists at price.
  void erase(Price price) noexcept {
    std::size_t slot = 0;
    if (slot_of(price, slot)) {
      assert(slots_[slot] != kInvalidIndex && "erase: no level at this price");
      remove_slot(slot);
    } else {
      [[maybe_unused]] const std::size_t erased = fallback_.erase(price);
      assert(erased == 1 && "erase: no level at this price");
    }
  }

  // Checks that the array, the three bitmap levels, the count and the cached
  // best slot agree with each other; for tests. O(kSlots).
  [[nodiscard]] bool invariants_hold() const noexcept {
    std::size_t count = 0;
    std::size_t brute_best = kNone;
    for (std::size_t s = 0; s < kSlots; ++s) {
      const bool has_level = slots_[s] != kInvalidIndex;
      const bool bit = ((bits0_[s >> 6] >> (s & 63)) & 1) != 0;
      if (has_level != bit) {
        return false;
      }
      if (has_level) {
        ++count;
        if (brute_best == kNone || is_better_slot(s, brute_best)) {
          brute_best = s;
        }
      }
    }
    for (std::size_t w = 0; w < kWords0; ++w) {
      if ((bits0_[w] != 0) != (((bits1_[w >> 6] >> (w & 63)) & 1) != 0)) {
        return false;
      }
    }
    for (std::size_t w = 0; w < kWords1; ++w) {
      if ((bits1_[w] != 0) != (((bits2_[w >> 6] >> (w & 63)) & 1) != 0)) {
        return false;
      }
    }
    return count == in_window_ && (count == 0 || brute_best == best_slot_);
  }

  // Lowest and highest price the window covers (valid after the first insert).
  [[nodiscard]] Price window_begin() const noexcept { return base_; }

  [[nodiscard]] Price window_end() const noexcept { return base_ + static_cast<Price>(kSlots); }

 private:
  static constexpr std::size_t kWords0 = kSlots / 64;   // 16,384
  static constexpr std::size_t kWords1 = kWords0 / 64;  // 256
  static constexpr std::size_t kWords2 = kWords1 / 64;  // 4
  static_assert(kWords2 >= 1 && kWords2 <= 64, "three bitmap levels cover 2^18 .. 2^24 slots");
  static constexpr std::size_t kNone = ~std::size_t{0};

  using FallbackCompare = std::conditional_t<S == Side::Buy, std::greater<Price>, std::less<Price>>;

  static constexpr std::uint64_t bits_from(std::size_t b) noexcept {
    return ~std::uint64_t{0} << b;
  }

  static constexpr std::uint64_t bits_upto(std::size_t b) noexcept {
    return ~std::uint64_t{0} >> (63 - b);
  }

  static unsigned low(std::uint64_t w) noexcept {
    return static_cast<unsigned>(std::countr_zero(w));
  }

  static unsigned high(std::uint64_t w) noexcept {
    return 63U - static_cast<unsigned>(std::countl_zero(w));
  }

  static constexpr bool is_better_slot(std::size_t a, std::size_t b) noexcept {
    return S == Side::Buy ? a > b : a < b;
  }

  bool slot_of(Price price, std::size_t& slot) const noexcept {
    if (!has_base_ || price < base_) {
      return false;
    }
    const auto offset = static_cast<std::uint64_t>(price - base_);
    if (offset >= kSlots) {
      return false;
    }
    slot = static_cast<std::size_t>(offset);
    return true;
  }

  // Window and fallback never hold the same price, so the comparison is strict.
  bool best_is_in_window() const noexcept {
    if (in_window_ == 0) {
      return false;
    }
    if (fallback_.empty()) {
      return true;
    }
    const Price window_best = base_ + static_cast<Price>(best_slot_);
    const Price fallback_best = fallback_.begin()->first;
    return S == Side::Buy ? window_best > fallback_best : window_best < fallback_best;
  }

  void set_bit(std::size_t slot) noexcept {
    const std::size_t w0 = slot >> 6;
    if (bits0_[w0] == 0) {  // word becomes non-empty: record it one level up
      const std::size_t w1 = w0 >> 6;
      if (bits1_[w1] == 0) {
        bits2_[w1 >> 6] |= std::uint64_t{1} << (w1 & 63);
      }
      bits1_[w1] |= std::uint64_t{1} << (w0 & 63);
    }
    bits0_[w0] |= std::uint64_t{1} << (slot & 63);
  }

  void clear_bit(std::size_t slot) noexcept {
    const std::size_t w0 = slot >> 6;
    bits0_[w0] &= ~(std::uint64_t{1} << (slot & 63));
    if (bits0_[w0] == 0) {  // word becomes empty: clear it one level up
      const std::size_t w1 = w0 >> 6;
      bits1_[w1] &= ~(std::uint64_t{1} << (w0 & 63));
      if (bits1_[w1] == 0) {
        bits2_[w1 >> 6] &= ~(std::uint64_t{1} << (w1 & 63));
      }
    }
  }

  void remove_slot(std::size_t slot) noexcept {
    slots_[slot] = kInvalidIndex;
    clear_bit(slot);
    --in_window_;
    if (slot == best_slot_ && in_window_ > 0) {
      best_slot_ = S == Side::Buy ? last_at_or_below(slot) : first_at_or_above(slot);
      assert(best_slot_ != kNone);
    }
  }

  // Lowest slot >= s that holds a level, or kNone.
  std::size_t first_at_or_above(std::size_t s) const noexcept {
    std::size_t w0 = s >> 6;
    if (const std::uint64_t m = bits0_[w0] & bits_from(s & 63); m != 0) {
      return (w0 << 6) + low(m);  // same word
    }
    std::size_t w1 = w0 >> 6;
    std::uint64_t m1 = (w0 & 63) == 63 ? 0 : bits1_[w1] & bits_from((w0 & 63) + 1);
    if (m1 == 0) {  // no later word in this group of 64 words: go one level up
      std::size_t w2 = w1 >> 6;
      std::uint64_t m2 = (w1 & 63) == 63 ? 0 : bits2_[w2] & bits_from((w1 & 63) + 1);
      while (m2 == 0) {
        if (++w2 == kWords2) {
          return kNone;
        }
        m2 = bits2_[w2];
      }
      w1 = (w2 << 6) + low(m2);
      m1 = bits1_[w1];
    }
    w0 = (w1 << 6) + low(m1);
    return (w0 << 6) + low(bits0_[w0]);
  }

  // Highest slot <= s that holds a level, or kNone.
  std::size_t last_at_or_below(std::size_t s) const noexcept {
    std::size_t w0 = s >> 6;
    if (const std::uint64_t m = bits0_[w0] & bits_upto(s & 63); m != 0) {
      return (w0 << 6) + high(m);  // same word
    }
    std::size_t w1 = w0 >> 6;
    std::uint64_t m1 = (w0 & 63) == 0 ? 0 : bits1_[w1] & bits_upto((w0 & 63) - 1);
    if (m1 == 0) {  // no earlier word in this group of 64 words: go one level up
      std::size_t w2 = w1 >> 6;
      std::uint64_t m2 = (w1 & 63) == 0 ? 0 : bits2_[w2] & bits_upto((w1 & 63) - 1);
      while (m2 == 0) {
        if (w2 == 0) {
          return kNone;
        }
        m2 = bits2_[--w2];
      }
      w1 = (w2 << 6) + high(m2);
      m1 = bits1_[w1];
    }
    w0 = (w1 << 6) + high(m1);
    return (w0 << 6) + high(bits0_[w0]);
  }

  HugePageArray<Index> slots_;
  std::unique_ptr<std::uint64_t[]> bits0_;
  std::uint64_t bits1_[kWords1]{};
  std::uint64_t bits2_[kWords2]{};
  std::map<Price, Index, FallbackCompare> fallback_;  // prices outside the window, best first
  Price base_{0};
  bool has_base_{false};
  std::size_t in_window_{0};
  std::size_t best_slot_{0};  // valid when in_window_ > 0
};

}  // namespace me
