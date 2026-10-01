#pragma once

#include <cstddef>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

// ME_HUGE_PAGES selects whether large arrays ask for transparent huge pages.
// Default 1. Build with -DME_HUGE_PAGES=0 (CMake: -DME_HUGE_PAGES=OFF, or the
// matching_engine_nothp target) to compile the advice out, so the same code can
// be measured with and without huge pages in one benchmark session.
#ifndef ME_HUGE_PAGES
#define ME_HUGE_PAGES 1
#endif

#if ME_HUGE_PAGES && defined(__linux__)
#include <sys/mman.h>
#endif

#if ME_HUGE_PAGES && defined(__linux__) && defined(MADV_HUGEPAGE)
#define ME_DETAIL_HUGE_PAGE_ADVICE 1
#else
#define ME_DETAIL_HUGE_PAGE_ADVICE 0
#endif

namespace me {

// True when HugePageArray requests huge pages for arrays of 2 MiB or more.
// Whether the kernel grants them is decided at run time by
// /sys/kernel/mm/transparent_hugepage/enabled (always / madvise / never).
inline constexpr bool kHugePageAdvice = ME_DETAIL_HUGE_PAGE_ADVICE != 0;

// Fixed-size array ownership with best-effort transparent huge-page advice.
// Huge pages are requested, never required; the kernel chooses actual backing.
// Arrays smaller than 2 MiB use ordinary new[]. Larger arrays use aligned
// storage, advised BEFORE initialisation, with ordinary allocation as fallback.
// No allocation or backend decision occurs during indexed access.
//
// T must be default-constructible and trivially destructible. Construction may
// throw: the standard uninitialised algorithms clean up constructed elements,
// and the local owner releases the allocation. Aligned storage needs no
// per-element destruction because of the trivial-destructor restriction.
template <typename T>
class HugePageArray {
  static_assert(std::is_default_constructible_v<T>,
                "HugePageArray requires a default-constructible element");
  static_assert(std::is_trivially_destructible_v<T>,
                "HugePageArray requires a trivially destructible element");

 public:
  enum class Initialisation { Value, Default };
  static constexpr std::size_t kHugePageSize = std::size_t{2} << 20;

  explicit HugePageArray(std::size_t count, Initialisation init = Initialisation::Value)
      : count_(count) {
    constexpr auto max = std::numeric_limits<std::size_t>::max();
    if (count > max / sizeof(T)) {
      throw std::length_error("HugePageArray: byte size overflow");
    }
    if (count == 0) return;
    const std::size_t bytes = count * sizeof(T);
#if ME_DETAIL_HUGE_PAGE_ADVICE
    if (bytes >= kHugePageSize && alignof(T) <= kHugePageSize) {
      if (bytes > max - (kHugePageSize - 1)) {
        throw std::length_error("HugePageArray: rounded size overflow");
      }
      const std::size_t rounded = (bytes + kHugePageSize - 1) & ~(kHugePageSize - 1);
      // A failed aligned allocation falls back to ordinary memory below, so it
      // must not reach a process-wide new-handler (configure_process() installs
      // one that ends the program): suspend it for this one attempt.
      const std::new_handler handler = std::set_new_handler(nullptr);
      void* raw = ::operator new(rounded, std::align_val_t{kHugePageSize}, std::nothrow);
      static_cast<void>(std::set_new_handler(handler));
      if (raw != nullptr) {
        Owner pending(static_cast<T*>(raw), Deleter{true});
        // Failure changes only page-backing eligibility, not memory validity.
        static_cast<void>(::madvise(raw, rounded, MADV_HUGEPAGE));
        if (init == Initialisation::Value) {
          std::uninitialized_value_construct_n(pending.get(), count);
        } else {
          std::uninitialized_default_construct_n(pending.get(), count);
        }
        storage_ = std::move(pending);
        return;
      }
    }
#endif
    (void)bytes;
    // Ordinary allocation also handles over-aligned T through new[].
    auto ordinary = init == Initialisation::Value ? std::make_unique<T[]>(count)
                                                  : std::make_unique_for_overwrite<T[]>(count);
    storage_.reset(ordinary.release());
  }

  HugePageArray(const HugePageArray&) = delete;
  HugePageArray& operator=(const HugePageArray&) = delete;
  HugePageArray(HugePageArray&&) = delete;
  HugePageArray& operator=(HugePageArray&&) = delete;
  ~HugePageArray() = default;

  [[nodiscard]] T* data() noexcept { return storage_.get(); }

  [[nodiscard]] const T* data() const noexcept { return storage_.get(); }

  [[nodiscard]] T& operator[](std::size_t i) noexcept { return storage_[i]; }

  [[nodiscard]] const T& operator[](std::size_t i) const noexcept { return storage_[i]; }

  [[nodiscard]] std::size_t size() const noexcept { return count_; }

  // Allocation route only: this does NOT report actual huge-page backing.
  [[nodiscard]] bool uses_aligned_allocation() const noexcept {
    return storage_.get_deleter().aligned;
  }

 private:
  struct Deleter {
    bool aligned{false};

    void operator()(T* ptr) const noexcept {
      if (aligned)
        ::operator delete(ptr, std::align_val_t{kHugePageSize});
      else
        delete[] ptr;
    }
  };

  using Owner = std::unique_ptr<T[], Deleter>;
  // Exactly one owner; its deleter records the matching deallocation route.
  Owner storage_{nullptr, Deleter{false}};
  std::size_t count_;
};

}  // namespace me
