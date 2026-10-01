// Tests for HugePageArray: both allocation routes, value and default
// initialisation, alignment, size limits and exception safety.
//
// Built into unit_tests (advice compiled in) and unit_tests_nothp
// (ME_HUGE_PAGES=0), so both routes are covered on every machine. Whether the
// kernel really backs an array with 2 MiB pages depends on the system policy
// (/sys/kernel/mm/transparent_hugepage/enabled), so it is reported, never required.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>

#include "doctest.h"
#include "memory/huge_page_array.hpp"
#include "memory/slab_pool.hpp"

namespace {

using me::HugePageArray;
using Array = HugePageArray<std::uint64_t>;

constexpr std::size_t kElementsPerHugePage = Array::kHugePageSize / sizeof(std::uint64_t);

struct alignas(4096) AlignedItem {
  std::uint64_t value;
};

struct Throws {
  Throws() { throw std::runtime_error("deliberate constructor failure"); }
};

struct DefaultValue {
  std::uint64_t value{123};
};

// Sum of AnonHugePages (kB) over the mappings of /proc/self/smaps that overlap
// [p, p + bytes). 0 if smaps is not available.
std::size_t anon_huge_kib(const void* p, std::size_t bytes) {
  std::ifstream smaps("/proc/self/smaps");
  const auto lo = reinterpret_cast<std::uintptr_t>(p);
  const auto hi = lo + bytes;
  std::size_t kib = 0;
  bool overlaps = false;
  std::string line;
  while (std::getline(smaps, line)) {
    unsigned long long begin = 0;
    unsigned long long end = 0;
    if (std::sscanf(line.c_str(), "%llx-%llx ", &begin, &end) == 2) {  // mapping header
      overlaps = begin < hi && end > lo;
      continue;
    }
    if (overlaps && line.rfind("AnonHugePages:", 0) == 0) {
      kib += static_cast<std::size_t>(std::stoull(line.substr(14)));
    }
  }
  return kib;
}

std::string thp_policy() {
  std::ifstream policy("/sys/kernel/mm/transparent_hugepage/enabled");
  std::string text;
  std::getline(policy, text);
  return text.empty() ? "unknown" : text;
}

}  // namespace

TEST_CASE("HugePageArray: empty and small arrays use ordinary allocation") {
  Array empty(0);
  CHECK(empty.size() == 0);
  CHECK(empty.data() == nullptr);
  CHECK_FALSE(empty.uses_aligned_allocation());

  Array small(7);
  CHECK(small.size() == 7);
  CHECK_FALSE(small.uses_aligned_allocation());
}

TEST_CASE(
    "HugePageArray: arrays of 2 MiB or more take the aligned route iff the advice is built in") {
  Array large(kElementsPerHugePage);
  CHECK(large.uses_aligned_allocation() == me::kHugePageAdvice);
  if (large.uses_aligned_allocation()) {
    CHECK(reinterpret_cast<std::uintptr_t>(large.data()) % Array::kHugePageSize == 0);
  }
}

TEST_CASE(
    "HugePageArray: value initialisation zeroes, default initialisation leaves elements to the "
    "caller") {
  for (const std::size_t count : {std::size_t{7}, kElementsPerHugePage + 1}) {
    CAPTURE(count);
    Array zeroed(count);
    std::size_t non_zero = 0;
    for (std::size_t i = 0; i < count; ++i) {
      non_zero += zeroed[i] != 0;
    }
    CHECK(non_zero == 0);

    Array filled(count, Array::Initialisation::Default);
    for (std::size_t i = 0; i < count; ++i) {
      filled[i] = i + 1;
    }
    const Array& view = filled;
    CHECK(view[0] == 1);
    CHECK(view[count - 1] == count);  // last element of a size rounded up to 4 MiB
  }

  HugePageArray<DefaultValue> defaults(3);
  CHECK(defaults[2].value == 123);  // default member initialisers run
}

TEST_CASE("HugePageArray: over-aligned element types keep their alignment") {
  HugePageArray<AlignedItem> aligned(1);
  CHECK(reinterpret_cast<std::uintptr_t>(aligned.data()) % alignof(AlignedItem) == 0);
}

TEST_CASE("HugePageArray: sizes that overflow are rejected") {
  CHECK_THROWS_AS(Array(std::numeric_limits<std::size_t>::max()), std::length_error);
  // Fits in size_t, but not once rounded up to 2 MiB. Only the aligned route
  // rounds; the ordinary route would just ask new[] for it (and a sanitizer
  // build aborts on such a request instead of throwing), so it is not tried.
  if (me::kHugePageAdvice) {
    CHECK_THROWS_AS(Array(std::numeric_limits<std::size_t>::max() / sizeof(std::uint64_t)),
                    std::length_error);
  }
}

TEST_CASE(
    "HugePageArray: a throwing element constructor propagates (memory released by the owner)") {
  using ThrowArray = HugePageArray<Throws>;
  for (const auto init : {ThrowArray::Initialisation::Value, ThrowArray::Initialisation::Default}) {
    CHECK_THROWS_WITH_AS(ThrowArray(ThrowArray::kHugePageSize, init),
                         "deliberate constructor failure", std::runtime_error);
  }
}

TEST_CASE("SlabPool with zero capacity hands out nothing") {
  me::SlabPool<std::uint64_t> pool(0);
  CHECK(pool.capacity() == 0);
  CHECK(pool.allocate(1) == me::kInvalidIndex);
  CHECK(pool.full());
}

TEST_CASE("HugePageArray: report the kernel's actual backing (informational)") {
  constexpr std::size_t kHugePages = 4;
  Array array(kHugePages * kElementsPerHugePage);  // value-initialised: every page touched
  const std::size_t requested_kib = kHugePages * Array::kHugePageSize / 1024;
  const std::size_t backed_kib = anon_huge_kib(array.data(), kHugePages * Array::kHugePageSize);
  MESSAGE("huge-page advice " << std::string(me::kHugePageAdvice ? "on" : "off")
                              << "; THP policy: " << thp_policy() << "; AnonHugePages backing "
                              << backed_kib << " of " << requested_kib << " kB");
  // No assertion: the result depends on the system policy, and with THP=always
  // the kernel may merge neighbouring mappings, so the sum can include them.
}
