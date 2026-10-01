#pragma once

#include <cstdint>

#include "common/types.hpp"
#include "memory/slab_pool.hpp"

namespace me {

// One resting order, stored in SlabPool<OrderNode> and linked into the FIFO
// queue of its price level. Price is not stored: the level owns it.
struct OrderNode {
  OrderId order_id{0};
  Quantity quantity{0};
  std::uint32_t prev_order{kInvalidIndex};
  std::uint32_t next_order{kInvalidIndex};
  std::uint32_t level_idx{kInvalidIndex};
  Side side{Side::Buy};                 // needed by the cancel path only
  std::uint8_t padding[3] = {0, 0, 0};  // explicit, so the 32-byte size is visible here
};

static_assert(sizeof(OrderNode) == 32, "two nodes per 64-byte cache line");
}  // namespace me
