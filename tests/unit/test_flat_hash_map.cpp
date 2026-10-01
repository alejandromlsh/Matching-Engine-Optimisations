// Tests for FlatHashMap: a randomised comparison against std::unordered_map,
// targeted edge cases of Robin Hood probing and backward-shift deletion, the
// probe-distance limit, and key patterns the hash must spread.
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <unordered_map>

#include "containers/flat_hash_map.hpp"
#include "containers/std_hash_map.hpp"
#include "doctest.h"
#include "optimised_book/container_concepts.hpp"

namespace {

using me::FlatHashMap;
using me::IdentityHash;
using me::SplitMix64Hash;

// Both index types satisfy what the order book requires.
static_assert(me::OrderIndexMap<FlatHashMap<me::OrderId, std::uint32_t>>);
static_assert(me::OrderIndexMap<me::StdHashMap<me::OrderId, std::uint32_t>>);

// Test hashes that force collisions. They return values below the table size,
// so the map's xor-fold leaves them unchanged and the home bucket is exactly
// the returned value.
struct Low4Hash {  // only 16 distinct homes: long runs and frequent wrap-around

  [[nodiscard]] constexpr std::uint64_t operator()(std::uint64_t key) const noexcept {
    return key & 15;
  }
};

struct SameHomeHash {  // every key in bucket 5, except keys with bit 32 set (bucket 4)

  [[nodiscard]] constexpr std::uint64_t operator()(std::uint64_t key) const noexcept {
    return (key >> 32) != 0 ? 4 : 5;
  }
};

// Applies `ops` random operations (insert, erase, take) with keys in
// [1, key_range] to a FlatHashMap and to std::unordered_map, and counts every
// result that differs. Every 97 operations it also checks the invariants and
// looks up every key in the range.
template <typename Hash>
int count_mismatches(std::uint64_t seed, std::size_t max_elements, std::uint64_t key_range,
                     int ops) {
  FlatHashMap<std::uint64_t, std::uint32_t, Hash> map(max_elements);
  std::unordered_map<std::uint64_t, std::uint32_t> reference;
  std::mt19937_64 rng(seed);
  int mismatches = 0;

  for (int i = 0; i < ops; ++i) {
    const std::uint64_t key = rng() % key_range + 1;
    const auto value = static_cast<std::uint32_t>(i);
    switch (rng() % 4) {
      case 0:
      case 1:
        if (!reference.contains(key)) {  // insert_unique requires an absent key
          const bool inserted = map.insert_unique(key, value);
          const bool room = reference.size() < max_elements;
          mismatches += (inserted != room);
          if (inserted) {
            reference.emplace(key, value);
          }
        }
        break;
      case 2:
        mismatches += (map.erase(key) != (reference.erase(key) == 1));
        break;
      default: {
        const auto taken = map.take(key);
        const auto it = reference.find(key);
        if (taken.has_value() != (it != reference.end())) {
          ++mismatches;
        } else if (taken.has_value() && *taken != it->second) {
          ++mismatches;
        }
        if (it != reference.end()) {
          reference.erase(it);
        }
      }
    }
    mismatches += (map.size() != reference.size());

    if (i % 97 == 0) {
      mismatches += !map.invariants_hold();
      for (std::uint64_t probe = 1; probe <= key_range; ++probe) {
        const std::uint32_t* found = map.find(probe);
        const auto it = reference.find(probe);
        if ((found != nullptr) != (it != reference.end())) {
          ++mismatches;
        } else if (found != nullptr && *found != it->second) {
          ++mismatches;
        }
      }
    }
  }
  mismatches += !map.invariants_hold();
  return mismatches;
}

}  // namespace

// ---------------------------------------------------------------------------
// Randomised comparison with std::unordered_map
// ---------------------------------------------------------------------------

TEST_CASE("FlatHashMap matches std::unordered_map on random operations") {
  for (std::uint64_t seed = 1; seed <= 20; ++seed) {
    CAPTURE(seed);
    // Default hash: 32 keys out of 100 possible, 64 buckets.
    CHECK(count_mismatches<IdentityHash>(seed, 32, 100, 20'000) == 0);
    // Scrambling hash.
    CHECK(count_mismatches<SplitMix64Hash>(seed, 32, 100, 20'000) == 0);
    // Heavy collisions: 16 homes, long runs that wrap around the end.
    CHECK(count_mismatches<Low4Hash>(seed, 32, 100, 20'000) == 0);
    // Nearly full small table (7 keys, 16 buckets), 16 possible keys.
    CHECK(count_mismatches<Low4Hash>(seed, 7, 16, 20'000) == 0);
    // Smallest table: one key.
    CHECK(count_mismatches<IdentityHash>(seed, 1, 4, 2'000) == 0);
  }
}

// ---------------------------------------------------------------------------
// Targeted cases
// ---------------------------------------------------------------------------

TEST_CASE("Table size is a power of two with load factor at most 0.5") {
  CHECK(FlatHashMap<std::uint64_t, std::uint32_t>(1).bucket_count() == 2);
  CHECK(FlatHashMap<std::uint64_t, std::uint32_t>(3).bucket_count() == 8);
  CHECK(FlatHashMap<std::uint64_t, std::uint32_t>(8).bucket_count() == 16);
  CHECK(FlatHashMap<std::uint64_t, std::uint32_t>(std::size_t{1} << 20).bucket_count() ==
        (std::size_t{1} << 21));
}

TEST_CASE("Basic insert, find, take and erase") {
  FlatHashMap<std::uint64_t, std::uint32_t> map(16);
  CHECK(map.empty());
  REQUIRE(map.insert_unique(1'000'008, 42));
  CHECK(map.size() == 1);
  CHECK(map.contains(1'000'008));
  REQUIRE(map.find(1'000'008) != nullptr);
  CHECK(*map.find(1'000'008) == 42);
  CHECK(map.find(7) == nullptr);

  CHECK(map.take(1'000'008) == std::optional<std::uint32_t>{42});
  CHECK_FALSE(map.contains(1'000'008));
  CHECK_FALSE(map.take(1'000'008).has_value());
  CHECK_FALSE(map.erase(1'000'008));
  CHECK(map.empty());
  CHECK(map.invariants_hold());
}

TEST_CASE("Values can be updated through find") {
  FlatHashMap<std::uint64_t, std::uint32_t> map(4);
  REQUIRE(map.insert_unique(5, 1));
  *map.find(5) = 9;
  CHECK(*map.find(5) == 9);
}

TEST_CASE("Runs that wrap around the end of the table") {
  FlatHashMap<std::uint64_t, std::uint32_t, Low4Hash> map(8);  // 16 buckets
  REQUIRE(map.bucket_count() == 16);
  // All four keys have home 15, the last bucket: three of them wrap to 0, 1, 2.
  for (const std::uint64_t key : {15ULL, 31ULL, 47ULL, 63ULL}) {
    REQUIRE(map.insert_unique(key, static_cast<std::uint32_t>(key)));
  }
  CHECK(map.invariants_hold());

  // Removing the head of the run shifts the wrapped keys back across the end.
  CHECK(map.erase(15));
  CHECK(map.invariants_hold());
  for (const std::uint64_t key : {31ULL, 47ULL, 63ULL}) {
    CAPTURE(key);
    REQUIRE(map.find(key) != nullptr);
    CHECK(*map.find(key) == key);
  }
}

TEST_CASE("Erasing from the middle of a run keeps the other keys reachable") {
  FlatHashMap<std::uint64_t, std::uint32_t, Low4Hash> map(8);
  // Homes 3, 3, 4, 3, 5: one run starting at bucket 3.
  for (const std::uint64_t key : {3ULL, 19ULL, 4ULL, 35ULL, 5ULL}) {
    REQUIRE(map.insert_unique(key, static_cast<std::uint32_t>(key)));
  }
  REQUIRE(map.invariants_hold());

  CHECK(map.erase(19));
  CHECK(map.invariants_hold());
  for (const std::uint64_t key : {3ULL, 4ULL, 35ULL, 5ULL}) {
    CAPTURE(key);
    CHECK(map.contains(key));
  }
  CHECK_FALSE(map.contains(19));

  // The freed space is reused.
  REQUIRE(map.insert_unique(51, 51));  // home 3
  CHECK(map.invariants_hold());
  CHECK(map.size() == 5);
}

TEST_CASE("A full map rejects inserts and accepts them again after an erase") {
  FlatHashMap<std::uint64_t, std::uint32_t> map(3);
  for (std::uint64_t key = 1; key <= 3; ++key) {
    REQUIRE(map.insert_unique(key, 1));
  }
  CHECK_FALSE(map.insert_unique(9, 1));
  CHECK(map.size() == 3);
  CHECK_FALSE(map.contains(9));

  CHECK(map.erase(2));
  CHECK(map.insert_unique(9, 1));
  CHECK(map.contains(9));
  CHECK(map.invariants_hold());
}

// ---------------------------------------------------------------------------
// Probe-distance limit
// ---------------------------------------------------------------------------

TEST_CASE("Inserts beyond the probe-distance limit fail and leave the map unchanged") {
  FlatHashMap<std::uint64_t, std::uint32_t, SameHomeHash> map(400);  // 1,024 buckets

  // All keys share home 5: the n-th key needs distance n.
  int inserted = 0;
  for (std::uint64_t key = 0; key < 400; ++key) {
    if (!map.insert_unique(key, static_cast<std::uint32_t>(key))) {
      break;
    }
    ++inserted;
  }
  CHECK(inserted == FlatHashMap<std::uint64_t, std::uint32_t>::kMaxDist);  // 255
  CHECK(map.invariants_hold());

  // Home 4 is empty: this key fits without moving anything.
  CHECK(map.insert_unique((std::uint64_t{1} << 32) | 1, 1));
  // A second key with home 4 would push the whole run forward, including the
  // key already at distance 255: it must be rejected before anything moves.
  CHECK_FALSE(map.insert_unique((std::uint64_t{1} << 32) | 2, 1));
  CHECK(map.invariants_hold());
  CHECK(map.size() == 256);
  for (std::uint64_t key = 0; key < 255; ++key) {
    REQUIRE(map.find(key) != nullptr);
    CHECK(*map.find(key) == key);
  }
}

// ---------------------------------------------------------------------------
// Key patterns the default hash must spread
// ---------------------------------------------------------------------------

TEST_CASE("Sequential and power-of-two-strided keys never hit the probe limit") {
  // With a plain identity hash, keys that differ only above bit 18 would all
  // share one home bucket of this 2^18-bucket table. The xor-fold spreads them.
  for (const unsigned stride_bits : {0U, 1U, 3U, 8U, 16U, 17U, 18U, 20U, 21U, 24U, 32U, 40U, 46U}) {
    CAPTURE(stride_bits);
    FlatHashMap<std::uint64_t, std::uint32_t> map(std::size_t{1} << 17);
    int failed = 0;
    for (std::uint64_t i = 0; i < 100'000; ++i) {
      failed += !map.insert_unique(1 + (i << stride_bits), 1);
    }
    int missing = 0;
    for (std::uint64_t i = 0; i < 100'000; ++i) {
      missing += !map.contains(1 + (i << stride_bits));
    }
    CHECK(failed == 0);
    CHECK(missing == 0);
    CHECK(map.size() == 100'000);
  }
}
