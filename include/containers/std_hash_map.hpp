#pragma once

// std::unordered_map behind the same interface as FlatHashMap, so the optimised
// book can be built with either index. The tests check at compile time that it
// satisfies OrderIndexMap; FlatHashMap itself is tested against std::unordered_map.

#include <cstddef>
#include <optional>
#include <unordered_map>

namespace me {

template <typename Key, typename Value>
class StdHashMap {
 public:
  using key_type = Key;
  using mapped_type = Value;

  // Buckets for max_elements keys are reserved up front, so the map never
  // rehashes; it still allocates one node per inserted key.
  explicit StdHashMap(std::size_t max_elements) : max_size_{max_elements} {
    map_.reserve(max_elements);
  }

  StdHashMap(const StdHashMap&) = delete;
  StdHashMap& operator=(const StdHashMap&) = delete;
  StdHashMap(StdHashMap&&) = delete;
  StdHashMap& operator=(StdHashMap&&) = delete;
  ~StdHashMap() = default;

  [[nodiscard]] std::size_t size() const noexcept { return map_.size(); }

  [[nodiscard]] bool empty() const noexcept { return map_.empty(); }

  [[nodiscard]] std::size_t max_size() const noexcept { return max_size_; }

  [[nodiscard]] bool insert_unique(Key key, Value value) {
    if (map_.size() == max_size_) [[unlikely]] {
      return false;
    }
    return map_.emplace(key, value).second;
  }

  [[nodiscard]] Value* find(Key key) noexcept {
    const auto it = map_.find(key);
    return it == map_.end() ? nullptr : &it->second;
  }

  [[nodiscard]] const Value* find(Key key) const noexcept {
    const auto it = map_.find(key);
    return it == map_.end() ? nullptr : &it->second;
  }

  [[nodiscard]] bool contains(Key key) const noexcept { return map_.contains(key); }

  bool erase(Key key) noexcept { return map_.erase(key) == 1; }

  [[nodiscard]] std::optional<Value> take(Key key) noexcept {
    const auto it = map_.find(key);
    if (it == map_.end()) {
      return std::nullopt;
    }
    const Value value = it->second;
    map_.erase(it);
    return value;
  }

 private:
  std::unordered_map<Key, Value> map_;
  std::size_t max_size_;
};

}  // namespace me
