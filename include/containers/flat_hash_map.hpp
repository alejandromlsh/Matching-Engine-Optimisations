#pragma once

// Open-addressing hash map with Robin Hood linear probing and backward-shift
// deletion, for integer keys and small trivially copyable values.
//
// Layout: one contiguous array of buckets, allocated and zeroed once in the
// constructor. Each bucket stores the key, the value and its probe distance:
//
//   dist == 0   empty bucket
//   dist == 1   the key sits in its home bucket
//   dist == n   the key sits n - 1 buckets after its home
//
// Invariant: inside a run of occupied buckets, keys are ordered by home bucket.
// This gives every operation an early exit: a lookup for a key whose probe
// distance would be d stops at the first bucket that is empty or holds a key
// with dist < d, because the key cannot be stored further on.
//
// Deletion shifts the following keys of the run back by one bucket instead of
// leaving a tombstone, so the table does not degrade under insert/erase churn.
//
// Capacity is fixed at construction: max_elements keys, in a power-of-two table
// of at least 2 * max_elements buckets (load factor <= 0.5). The table never
// rehashes and never allocates after construction.
//
// Home bucket: Hash (identity by default) followed by an xor-fold of the high
// bits into the low bits. Order ids are mostly increasing, so with the identity
// the ids live at any moment occupy a narrow band of the table: inserts and
// lookups hit a few hot cache lines and pages instead of random ones. The fold
// keeps that locality and still spreads keys that differ only in their high
// bits (e.g. ids with a power-of-two stride). A scrambling hash
// (SplitMix64Hash) spreads any key pattern evenly but destroys the locality.
//
// No fixed hash resists keys chosen to collide. If they do, probe distances
// grow until kMaxDist and further inserts fail cleanly (the map is unchanged);
// the order book reports them as rejected orders.
//
// Pointer stability: insert_unique(), erase() and take() move other keys to
// different buckets. A pointer returned by find() is valid only until the next
// call that modifies the map. Copy the value out if it is needed later.
//
// The map owns a large buffer and is meant to be created once (one per order
// book), so it is neither copyable nor movable. There is no moved-from state.

#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>

#include "memory/huge_page_array.hpp"

namespace me {

// Default: keep the key as is; the map folds it into the table (see above).
struct IdentityHash {
  [[nodiscard]] constexpr std::uint64_t operator()(std::uint64_t key) const noexcept { return key; }
};

// splitmix64 finaliser: full avalanche, for keys without sequential structure.
struct SplitMix64Hash {
  [[nodiscard]] constexpr std::uint64_t operator()(std::uint64_t key) const noexcept {
    key ^= key >> 30;
    key *= 0xbf58476d1ce4e5b9ULL;
    key ^= key >> 27;
    key *= 0x94d049bb133111ebULL;
    key ^= key >> 31;
    return key;
  }
};

template <typename Key, typename Value, typename Hash = IdentityHash>
class FlatHashMap {
  static_assert(std::is_unsigned_v<Key>, "FlatHashMap requires an unsigned integer key");
  static_assert(std::is_trivially_copyable_v<Value> && std::is_default_constructible_v<Value>,
                "FlatHashMap requires a small trivially copyable value");

 public:
  using key_type = Key;
  using mapped_type = Value;

  // Longest probe distance a bucket can record. An insert that would push any
  // key beyond it fails without modifying the map. At load <= 0.5, real probe
  // distances stay in single digits.
  static constexpr std::uint8_t kMaxDist = std::numeric_limits<std::uint8_t>::max();

  explicit FlatHashMap(std::size_t max_elements)
      : capacity_{table_size_for(max_elements)},
        mask_{capacity_ - 1},
        shift_{static_cast<unsigned>(std::countr_zero(capacity_))},
        max_size_{max_elements},
        buckets_{capacity_, HugePageArray<Bucket>::Initialisation::Value} {
  }  // value-initialised: all empty

  FlatHashMap(const FlatHashMap&) = delete;
  FlatHashMap& operator=(const FlatHashMap&) = delete;
  FlatHashMap(FlatHashMap&&) = delete;
  FlatHashMap& operator=(FlatHashMap&&) = delete;
  ~FlatHashMap() = default;

  [[nodiscard]] std::size_t size() const noexcept { return size_; }

  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

  [[nodiscard]] std::size_t max_size() const noexcept { return max_size_; }

  [[nodiscard]] std::size_t bucket_count() const noexcept { return capacity_; }

  // Inserts a key that is known not to be in the map (the order book checks for
  // duplicates before it inserts, so no duplicate scan is done here).
  // Returns false, leaving the map unchanged, if the map already holds
  // max_size() keys or if the insert would push a key beyond kMaxDist.
  [[nodiscard]] bool insert_unique(Key key, Value value) noexcept {
    assert(!contains(key) && "insert_unique: key already present");
    if (size_ == max_size_) [[unlikely]] {
      return false;
    }

    // 1. Insertion point: skip keys whose home is at or before ours; stop at an
    //    empty bucket or at a key that is closer to its home than we would be.
    std::size_t slot = home_of(key);
    std::uint32_t dist = 1;
    while (buckets_[slot].dist != 0 && buckets_[slot].dist >= dist) {
      slot = next(slot);
      ++dist;
    }
    if (dist > kMaxDist) [[unlikely]] {
      return false;
    }

    // 2. End of the run: every key between the insertion point and the next
    //    empty bucket moves one bucket forward, so its distance grows by one.
    //    Check all of them before changing anything.
    std::size_t end = slot;
    while (buckets_[end].dist != 0) {
      if (buckets_[end].dist == kMaxDist) [[unlikely]] {
        return false;
      }
      end = next(end);
    }

    // 3. Shift [slot, end) forward by one, starting from the back.
    while (end != slot) {
      const std::size_t prev = prev_of(end);
      buckets_[end] = buckets_[prev];
      ++buckets_[end].dist;
      end = prev;
    }
    buckets_[slot] = Bucket{key, value, static_cast<std::uint8_t>(dist)};
    ++size_;
    return true;
  }

  // Pointer to the value of key, or nullptr. See "Pointer stability" above.
  [[nodiscard]] Value* find(Key key) noexcept {
    const std::size_t slot = find_slot(key);
    return slot == kNotFound ? nullptr : &buckets_[slot].value;
  }

  [[nodiscard]] const Value* find(Key key) const noexcept {
    const std::size_t slot = find_slot(key);
    return slot == kNotFound ? nullptr : &buckets_[slot].value;
  }

  [[nodiscard]] bool contains(Key key) const noexcept { return find_slot(key) != kNotFound; }

  // Removes key. Returns false if it was not present.
  bool erase(Key key) noexcept {
    const std::size_t slot = find_slot(key);
    if (slot == kNotFound) {
      return false;
    }
    remove_at(slot);
    return true;
  }

  // Removes key and returns its value with a single probe sequence, or
  // std::nullopt if it was not present. Used by cancel, which needs both.
  [[nodiscard]] std::optional<Value> take(Key key) noexcept {
    const std::size_t slot = find_slot(key);
    if (slot == kNotFound) {
      return std::nullopt;
    }
    const Value value = buckets_[slot].value;
    remove_at(slot);
    return value;
  }

  // Checks the table's invariants; for tests. O(bucket_count()).
  [[nodiscard]] bool invariants_hold() const noexcept {
    std::size_t occupied = 0;
    for (std::size_t i = 0; i < capacity_; ++i) {
      const Bucket& bucket = buckets_[i];
      if (bucket.dist == 0) {
        continue;
      }
      ++occupied;
      // The recorded distance matches the actual distance from the home bucket.
      if (((i - home_of(bucket.key)) & mask_) + 1 != bucket.dist) {
        return false;
      }
      // Keys are ordered by home: a key that is not home follows an occupied
      // bucket whose distance is at least its own minus one.
      if (bucket.dist > 1 && buckets_[prev_of(i)].dist + 1 < bucket.dist) {
        return false;
      }
    }
    return occupied == size_;
  }

 private:
  // 16 bytes for Key = uint64_t, Value = uint32_t: four buckets per cache line.
  struct Bucket {
    Key key{};
    Value value{};
    std::uint8_t dist{0};
  };

  static constexpr std::size_t kNotFound = std::numeric_limits<std::size_t>::max();

  static std::size_t table_size_for(std::size_t max_elements) {
    if (max_elements == 0 || max_elements > (std::size_t{1} << 40)) {
      throw std::length_error("FlatHashMap: max_elements must be in [1, 2^40]");
    }
    return std::bit_ceil(2 * max_elements);
  }

  // Xor of all shift_-bit chunks of the hash: unchanged low bits for keys that
  // share their high bits, high bits folded in otherwise. Three iterations for
  // a 2^21-bucket table.
  [[nodiscard]] std::size_t home_of(Key key) const noexcept {
    const std::uint64_t h = Hash{}(key);
    std::uint64_t folded = h;
    for (unsigned s = shift_; s < 64; s += shift_) {
      folded ^= h >> s;
    }
    return static_cast<std::size_t>(folded) & mask_;
  }

  [[nodiscard]] std::size_t next(std::size_t slot) const noexcept { return (slot + 1) & mask_; }

  [[nodiscard]] std::size_t prev_of(std::size_t slot) const noexcept { return (slot - 1) & mask_; }

  [[nodiscard]] std::size_t find_slot(Key key) const noexcept {
    std::size_t slot = home_of(key);
    for (std::uint32_t dist = 1; dist <= kMaxDist; ++dist) {
      const Bucket& bucket = buckets_[slot];
      if (bucket.dist < dist) {  // empty, or a key closer to its home: ours cannot be further on
        return kNotFound;
      }
      if (bucket.key == key) {
        return slot;
      }
      slot = next(slot);
    }
    return kNotFound;
  }

  // Backward-shift deletion: pull the rest of the run one bucket back, until an
  // empty bucket or a key that is already in its home bucket.
  void remove_at(std::size_t slot) noexcept {
    std::size_t following = next(slot);
    while (buckets_[following].dist > 1) {
      buckets_[slot] = buckets_[following];
      --buckets_[slot].dist;
      slot = following;
      following = next(following);
    }
    buckets_[slot] = Bucket{};
    --size_;
  }

  std::size_t capacity_;
  std::size_t mask_;
  unsigned shift_;
  std::size_t max_size_;
  std::size_t size_{0};
  HugePageArray<Bucket> buckets_;
};

}  // namespace me
