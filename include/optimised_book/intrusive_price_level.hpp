#pragma once

#include <cassert>
#include <cstdint>

#include "common/types.hpp"
#include "memory/slab_pool.hpp"
#include "optimised_book/order_node.hpp"

namespace me {

// FIFO queue of resting orders at one price, linked through OrderNode indices.
// The level never allocates or frees nodes: the book owns their lifetime.
// Invariant: total_volume == sum of quantity over all nodes in the queue.
struct IntrusivePriceLevel {
  using Index = SlabPool<OrderNode>::Index;

  Price price{0};
  Quantity total_volume{0};
  Index head_order_idx{kInvalidIndex};  // oldest order, matched first
  Index tail_order_idx{kInvalidIndex};  // newest order, insertion point

  [[nodiscard]] bool empty() const noexcept { return head_order_idx == kInvalidIndex; }

  // Appends the node at order_idx to the back of the queue. O(1).
  void append(Index order_idx, SlabPool<OrderNode>& pool) noexcept {
    OrderNode& node = pool[order_idx];
    node.prev_order = tail_order_idx;
    node.next_order = kInvalidIndex;
    total_volume += node.quantity;

    if (tail_order_idx != kInvalidIndex) {
      pool[tail_order_idx].next_order = order_idx;
    } else {
      head_order_idx = order_idx;  // queue was empty
    }
    tail_order_idx = order_idx;
  }

  // Partial fill: lowers the node's open quantity and the level total together. O(1).
  void reduce(Index order_idx, Quantity by, SlabPool<OrderNode>& pool) noexcept {
    OrderNode& node = pool[order_idx];
    assert(by < node.quantity && "a full fill must use erase()");
    node.quantity -= by;
    total_volume -= by;
  }

  // Unlinks the node at order_idx (cancel or full fill). O(1). The caller
  // deallocates the node afterwards.
  void erase(Index order_idx, SlabPool<OrderNode>& pool) noexcept {
    OrderNode& node = pool[order_idx];
    assert(total_volume >= node.quantity);
    total_volume -= node.quantity;

    const Index prev_idx = node.prev_order;
    const Index next_idx = node.next_order;

    if (prev_idx != kInvalidIndex) {
      pool[prev_idx].next_order = next_idx;
    } else {
      head_order_idx = next_idx;  // it was the head
    }
    if (next_idx != kInvalidIndex) {
      pool[next_idx].prev_order = prev_idx;
    } else {
      tail_order_idx = prev_idx;  // it was the tail
    }

    node.prev_order = kInvalidIndex;
    node.next_order = kInvalidIndex;
  }
};

static_assert(sizeof(IntrusivePriceLevel) == 24);

}  // namespace me