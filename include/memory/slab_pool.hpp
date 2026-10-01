#pragma once

// Fixed-capacity object pool addressed by 32-bit indices.
//
//   Free slots form a singly linked list threaded through the slots themselves:
//     free_head_ -> [0] -> [1] -> [2] -> [3] -> kInvalidIndex
//
//   allocate() pops the head, deallocate() pushes onto it. Both are O(1), and no
//   heap allocation happens after construction. Indices (not pointers) are handed
//   out, so a node is 4 bytes to reference and stays valid for the pool's lifetime.

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "memory/huge_page_array.hpp"

namespace me {

inline constexpr std::uint32_t kInvalidIndex = std::numeric_limits<std::uint32_t>::max();

template <typename T>
class SlabPool {
  // The pool never runs destructors of objects still alive when it is cleared or
  // destroyed. Restricting T makes that safe instead of a silent leak.
  static_assert(std::is_trivially_destructible_v<T>,
                "SlabPool requires a trivially destructible T");

 public:
  using Index = std::uint32_t;

  explicit SlabPool(std::size_t capacity)
      : storage_{checked_capacity(capacity), HugePageArray<Slot>::Initialisation::Value},
        capacity_{static_cast<Index>(capacity)} {
    clear();
  }

  // One pool per book, created once: copying or moving it is never needed.
  SlabPool(const SlabPool&) = delete;
  SlabPool& operator=(const SlabPool&) = delete;

  // Puts every slot back on the free list. Also touches every slot once, so the
  // pages are faulted in at startup rather than on the first orders.
  void clear() noexcept {
    for (Index i = 0; i < capacity_; ++i) {
      storage_[i].next_free = (i + 1 < capacity_) ? i + 1 : kInvalidIndex;
    }
    free_head_ = (capacity_ > 0) ? 0 : kInvalidIndex;
    size_ = 0;
  }

  // Constructs a T in a free slot and returns its index, or kInvalidIndex if the
  // pool is full. The caller decides what "full" means (e.g. reject the order).
  template <typename... Args>
  [[nodiscard]] Index allocate(Args&&... args) noexcept(
      std::is_nothrow_constructible_v<T, Args...>) {
    if (free_head_ == kInvalidIndex) [[unlikely]] {
      return kInvalidIndex;
    }
    const Index index = free_head_;
    const Index next = storage_[index].next_free;  // read before the payload overwrites it
    std::construct_at(&storage_[index].payload, std::forward<Args>(args)...);
    free_head_ = next;  // only commit once construction has succeeded
    ++size_;
    return index;
  }

  void deallocate(Index index) noexcept {
    assert(index < capacity_);
    std::destroy_at(&storage_[index].payload);
    storage_[index].next_free = free_head_;
    free_head_ = index;
    --size_;
  }

  [[nodiscard]] inline T& operator[](Index index) noexcept {
    assert(index < capacity_);
    return storage_[index].payload;
  }

  [[nodiscard]] inline const T& operator[](Index index) const noexcept {
    assert(index < capacity_);
    return storage_[index].payload;
  }

  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }

  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

  [[nodiscard]] bool full() const noexcept { return free_head_ == kInvalidIndex; }

 private:
  // A slot holds either a live T or, while free, the index of the next free slot.
  // Sharing the bytes keeps a slot exactly sizeof(T) (if T >= 4 bytes).
  union Slot {
    T payload;
    Index next_free;

    Slot() noexcept {}  // constructs neither member; clear()/allocate() do that
  };

  static Index checked_capacity(std::size_t capacity) {
    if (capacity >= kInvalidIndex) {
      throw std::length_error("SlabPool capacity must be below kInvalidIndex");
    }
    return static_cast<Index>(capacity);
  }

  HugePageArray<Slot> storage_;
  Index capacity_{0};
  Index free_head_{kInvalidIndex};
  Index size_{0};
};

}  // namespace me
