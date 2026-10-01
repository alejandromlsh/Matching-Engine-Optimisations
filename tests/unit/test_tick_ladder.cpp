// Tests for TickLadder: a randomised comparison against StdMapLadder (std::map)
// on both sides, gaps that exercise every level of the bitmap, the window edges,
// prices outside the window (fallback map) and negative prices.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <vector>

#include "common/types.hpp"
#include "containers/std_map_ladder.hpp"
#include "containers/tick_ladder.hpp"
#include "doctest.h"
#include "memory/slab_pool.hpp"
#include "optimised_book/container_concepts.hpp"

namespace {

using me::kInvalidIndex;
using me::Price;
using me::Side;
using me::StdMapLadder;
using me::TickLadder;

static_assert(me::PriceLadder<TickLadder<Side::Buy>> && me::PriceLadder<TickLadder<Side::Sell>>);
static_assert(me::PriceLadder<StdMapLadder<Side::Buy>> &&
              me::PriceLadder<StdMapLadder<Side::Sell>>);

constexpr auto kSlots = static_cast<Price>(TickLadder<Side::Buy>::kSlots);

// TickLadder is a few MiB: allocate it on the heap.
template <Side S>
std::unique_ptr<TickLadder<S>> make_ladder() {
  return std::make_unique<TickLadder<S>>();
}

// Same contents, same best price and level.
template <Side S>
int differences(const TickLadder<S>& ladder, const StdMapLadder<S>& reference) {
  if (ladder.empty() != reference.empty() || ladder.size() != reference.size()) {
    return 1;
  }
  if (!reference.empty() && (ladder.best_price() != reference.best_price() ||
                             ladder.best_level() != reference.best_level())) {
    return 1;
  }
  return 0;
}

// Random inserts, erases at a price, erases of the best level and lookups, with
// prices drawn near the first price, at both window edges, anywhere in the
// window and far outside it. Every result is compared with std::map; the
// bitmap invariants are checked every 500 operations.
template <Side S>
int random_mismatches(std::uint64_t seed, int ops) {
  auto ladder = make_ladder<S>();
  StdMapLadder<S> reference;
  std::mt19937_64 rng(seed);
  std::vector<Price> present;  // prices that currently have a level
  int mismatches = 0;

  const Price first = 1'000'000 + static_cast<Price>(rng() % 1'000);  // places the window
  ladder->insert(first, 0);
  reference.insert(first, 0);
  present.push_back(first);
  const Price begin = ladder->window_begin();
  const Price end = ladder->window_end();

  auto random_price = [&]() -> Price {
    const auto r = static_cast<Price>(rng() % 1'000);
    switch (rng() % 6) {
      case 0:
        return first - 2'000 + static_cast<Price>(rng() % 4'000);  // near the first price
      case 1:
        return begin - 3 + r % 7;  // around the lower edge
      case 2:
        return end - 3 + r % 7;  // around the upper edge
      case 3:
        return begin + static_cast<Price>(rng() % static_cast<std::uint64_t>(kSlots));
      case 4:
        return begin - 1'000'000 + r;  // far below the window
      default:
        return end + 1'000'000 + r;  // far above the window
    }
  };

  for (int i = 1; i <= ops; ++i) {
    const auto level = static_cast<std::uint32_t>(i);
    switch (rng() % 5) {
      case 0:
      case 1: {
        const Price price = random_price();
        if (reference.find(price) == kInvalidIndex) {
          ladder->insert(price, level);
          reference.insert(price, level);
          present.push_back(price);
        }
        break;
      }
      case 2:
        if (!present.empty()) {
          const std::size_t k = rng() % present.size();
          const Price price = present[k];
          present[k] = present.back();
          present.pop_back();
          ladder->erase(price);
          reference.erase(price);
        }
        break;
      case 3:
        if (!reference.empty()) {
          const Price best = reference.best_price();
          ladder->erase_best();
          reference.erase_best();
          std::erase(present, best);
        }
        break;
      default: {
        const Price price = random_price();
        mismatches += (ladder->find(price) != reference.find(price));
      }
    }
    mismatches += differences(*ladder, reference);
    if (i % 500 == 0) {
      mismatches += !ladder->invariants_hold();
    }
  }
  return mismatches + !ladder->invariants_hold();
}

// Two levels `gap` slots apart inside the window: removing the best one must
// find the other, whatever bitmap level the search has to climb to.
template <Side S>
void check_gap(Price gap) {
  CAPTURE(gap);
  auto ladder = make_ladder<S>();
  const Price centre = 5'000'000;
  ladder->insert(centre, 1);  // places the window: [centre - 2^19, centre + 2^19)
  const Price begin = ladder->window_begin();
  // Best near one end of the window, the other level `gap` slots towards the other end.
  const Price best = S == Side::Sell ? begin : begin + kSlots - 1;
  const Price other = S == Side::Sell ? best + gap : best - gap;
  ladder->erase(centre);
  ladder->insert(other, 2);
  ladder->insert(best, 3);
  REQUIRE(ladder->best_price() == best);
  ladder->erase_best();
  CHECK(ladder->best_price() == other);
  CHECK(ladder->best_level() == 2);
  ladder->erase_best();
  CHECK(ladder->empty());
  CHECK(ladder->invariants_hold());
}

}  // namespace

// ---------------------------------------------------------------------------
// Randomised comparison with std::map
// ---------------------------------------------------------------------------

TEST_CASE("TickLadder matches std::map on random operations, both sides") {
  for (std::uint64_t seed = 1; seed <= 6; ++seed) {
    CAPTURE(seed);
    CHECK(random_mismatches<Side::Buy>(seed, 10'000) == 0);
    CHECK(random_mismatches<Side::Sell>(seed, 10'000) == 0);
  }
}

// ---------------------------------------------------------------------------
// Targeted cases
// ---------------------------------------------------------------------------

TEST_CASE("A new ladder is empty and the first price places the window around it") {
  auto ladder = make_ladder<Side::Sell>();
  CHECK(ladder->empty());
  CHECK(ladder->find(100) == kInvalidIndex);

  ladder->insert(10'250'000, 7);
  CHECK_FALSE(ladder->empty());
  CHECK(ladder->window_begin() == 10'250'000 - kSlots / 2);
  CHECK(ladder->window_end() == 10'250'000 + kSlots / 2);
  CHECK(ladder->best_price() == 10'250'000);
  CHECK(ladder->best_level() == 7);
  CHECK(ladder->find(10'250'000) == 7);
  CHECK(ladder->invariants_hold());
}

TEST_CASE("Best price: highest for bids, lowest for asks") {
  auto bids = make_ladder<Side::Buy>();
  auto asks = make_ladder<Side::Sell>();
  for (const Price price : {1'000'000, 1'000'300, 999'700, 1'000'100}) {
    bids->insert(price, static_cast<std::uint32_t>(price % 1'000));
    asks->insert(price, static_cast<std::uint32_t>(price % 1'000));
  }
  CHECK(bids->best_price() == 1'000'300);
  CHECK(asks->best_price() == 999'700);

  // Erasing a level that is not the best leaves the best unchanged.
  bids->erase(1'000'100);
  asks->erase(1'000'100);
  CHECK(bids->best_price() == 1'000'300);
  CHECK(asks->best_price() == 999'700);

  // Erasing the best moves to the next one.
  bids->erase_best();
  asks->erase_best();
  CHECK(bids->best_price() == 1'000'000);
  CHECK(asks->best_price() == 1'000'000);
  CHECK(bids->invariants_hold());
  CHECK(asks->invariants_hold());
}

TEST_CASE("Removing the best level finds the next one across every bitmap level") {
  // 1 and 63: same 64-slot word. 64, 65: next word. 4'095 .. 4'097: next
  // bits1 word. 262'143 .. 262'145: next bits2 word. kSlots - 1: the far end.
  for (const Price gap :
       {Price{1}, Price{63}, Price{64}, Price{65}, Price{4'095}, Price{4'096}, Price{4'097},
        Price{262'143}, Price{262'144}, Price{262'145}, kSlots - 1}) {
    check_gap<Side::Sell>(gap);
    check_gap<Side::Buy>(gap);
  }
}

TEST_CASE("Window edges: the first and last slot are inside, one beyond is the fallback") {
  auto ladder = make_ladder<Side::Sell>();
  ladder->insert(2'000'000, 1);
  const Price begin = ladder->window_begin();
  const Price end = ladder->window_end();

  ladder->insert(begin, 2);      // first slot
  ladder->insert(end - 1, 3);    // last slot
  ladder->insert(begin - 1, 4);  // fallback, below the window
  ladder->insert(end, 5);        // fallback, above the window
  CHECK(ladder->size() == 5);
  CHECK(ladder->invariants_hold());

  for (const Price price : {begin, end - 1, begin - 1, end}) {
    CAPTURE(price);
    CHECK(ladder->find(price) != kInvalidIndex);
  }
  // Lowest ask is begin - 1, in the fallback; then begin, in the window.
  CHECK(ladder->best_price() == begin - 1);
  ladder->erase_best();
  CHECK(ladder->best_price() == begin);
  ladder->erase(2'000'000);
  ladder->erase(end - 1);
  ladder->erase_best();                // begin
  CHECK(ladder->best_price() == end);  // only the fallback level is left
  ladder->erase(end);
  CHECK(ladder->empty());
  CHECK(ladder->invariants_hold());
}

TEST_CASE("The best price alternates correctly between the window and the fallback") {
  auto bids = make_ladder<Side::Buy>();
  bids->insert(1'000'000, 1);
  const Price above = bids->window_end() + 50;    // fallback, better than anything in the window
  const Price below = bids->window_begin() - 50;  // fallback, worse than anything in the window
  bids->insert(below, 2);
  CHECK(bids->best_price() == 1'000'000);
  bids->insert(above, 3);
  CHECK(bids->best_price() == above);
  CHECK(bids->best_level() == 3);
  bids->erase_best();
  CHECK(bids->best_price() == 1'000'000);
  bids->erase_best();
  CHECK(bids->best_price() == below);
  bids->erase_best();
  CHECK(bids->empty());
}

TEST_CASE("Negative prices") {
  auto asks = make_ladder<Side::Sell>();
  asks->insert(-22'500, 1);  // -2.25
  asks->insert(-5'000, 2);   // -0.5
  asks->insert(5'000, 3);    // 0.5
  CHECK(asks->best_price() == -22'500);
  asks->erase_best();
  CHECK(asks->best_price() == -5'000);
  CHECK(asks->find(5'000) == 3);
  CHECK(asks->invariants_hold());
}

TEST_CASE("A ladder can be emptied and filled again") {
  auto bids = make_ladder<Side::Buy>();
  for (int round = 0; round < 3; ++round) {
    CAPTURE(round);
    for (Price p = 0; p < 200; ++p) {
      bids->insert(1'000'000 + p * 37, static_cast<std::uint32_t>(p));
    }
    CHECK(bids->best_price() == 1'000'000 + 199 * 37);
    while (!bids->empty()) {
      bids->erase_best();
    }
    CHECK(bids->invariants_hold());
  }
}
