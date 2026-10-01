#pragma once

#include <poll.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>

#include "types.hpp"

namespace me {

// What MatchingEngine needs from an output sink.
template <typename T>
concept OutputSink = requires(T sink, Quantity qty, Price price, OrderId order_id) {
  { sink.on_trade(qty, price) } -> std::same_as<void>;
  { sink.on_order_fully_filled(order_id) } -> std::same_as<void>;
  { sink.on_order_partially_filled(order_id, qty) } -> std::same_as<void>;
  { sink.flush() } -> std::same_as<void>;
};

// Formats events straight into a 64 KiB buffer and writes it to a file descriptor
// (stdout by default) with write(2) when the buffer is full or flushed.
class StdoutSink {
 public:
  static constexpr std::size_t kBufferSize = 64 * 1024;  // one write(2) per 64 KiB of output

  explicit StdoutSink(int fd = STDOUT_FILENO) noexcept : fd_(fd) {}

  ~StdoutSink() noexcept { flush(); }

  // Not copyable: two copies would write the same buffered bytes twice.
  StdoutSink(const StdoutSink&) = delete;
  StdoutSink& operator=(const StdoutSink&) = delete;

  StdoutSink(StdoutSink&& other) noexcept
      : fd_(other.fd_), pos_(other.pos_), failed_{other.failed_} {
    std::memcpy(buffer_, other.buffer_, other.pos_);
    other.pos_ = 0;
  }

  StdoutSink& operator=(StdoutSink&& other) noexcept {
    if (this != &other) {
      flush();
      fd_ = other.fd_;
      pos_ = other.pos_;
      failed_ = other.failed_;
      std::memcpy(buffer_, other.buffer_, other.pos_);
      other.pos_ = 0;
    }
    return *this;
  }

  // msgtype 2: 2,<quantity>,<price>\n
  void on_trade(Quantity quantity, Price price) noexcept {
    ensure_capacity(64);  // a trade line is at most 30 bytes
    char* dst = buffer_ + pos_;

    *dst++ = '2';
    *dst++ = ',';
    dst = format_uint_to(dst, quantity);
    *dst++ = ',';
    dst = format_price_to(dst, price);
    *dst++ = '\n';

    pos_ = static_cast<std::size_t>(dst - buffer_);
  }

  // msgtype 3: 3,<orderid>\n
  void on_order_fully_filled(OrderId order_id) noexcept {
    ensure_capacity(32);
    char* dst = buffer_ + pos_;

    *dst++ = '3';
    *dst++ = ',';
    dst = format_uint_to(dst, order_id);
    *dst++ = '\n';

    pos_ = static_cast<std::size_t>(dst - buffer_);
  }

  // msgtype 4: 4,<orderid>,<quantity>\n
  void on_order_partially_filled(OrderId order_id, Quantity remaining_quantity) noexcept {
    ensure_capacity(48);
    char* dst = buffer_ + pos_;

    *dst++ = '4';
    *dst++ = ',';
    dst = format_uint_to(dst, order_id);
    *dst++ = ',';
    dst = format_uint_to(dst, remaining_quantity);
    *dst++ = '\n';

    pos_ = static_cast<std::size_t>(dst - buffer_);
  }

  // Writes the buffered bytes, retrying on EINTR and waiting on EAGAIN. Any other
  // error is reported once, and the sink is marked failed.
  void flush() noexcept {
    if (pos_ == 0 || failed_) {
      pos_ = 0;
      return;
    }

    std::size_t written_total = 0;
    while (written_total < pos_) {
      const ssize_t res = ::write(fd_, buffer_ + written_total, pos_ - written_total);
      if (res > 0) {
        written_total += static_cast<std::size_t>(res);
      } else if (res < 0 && errno == EINTR) {
        continue;
      } else if (res < 0 && errno == EAGAIN) {
        pollfd pfd{.fd = fd_, .events = POLLOUT, .revents = 0};
        ::poll(&pfd, 1, -1);
      } else {
        failed_ = true;
        std::cerr << "Error: write to output failed: " << std::strerror(res < 0 ? errno : EIO)
                  << '\n';
        break;  // Unrecoverable write error
      }
    }
    pos_ = 0;
  }

  [[nodiscard]] bool failed() const noexcept { return failed_; }

 private:
  inline void ensure_capacity(std::size_t needed) noexcept {
    if (pos_ + needed >= kBufferSize) [[unlikely]] {
      flush();
    }
  }

  // Formats an unsigned integer into dst using std::to_chars
  static inline char* format_uint_to(char* dst, std::uint64_t val) noexcept {
    constexpr int kMaxWholeDigits = std::numeric_limits<std::uint64_t>::digits10 + 1;
    auto [ptr, _] = std::to_chars(dst, dst + kMaxWholeDigits, val);
    return ptr;
  }

  int fd_{STDOUT_FILENO};
  std::size_t pos_{0};
  bool failed_{false};
  alignas(64) char buffer_[kBufferSize];
};

static_assert(OutputSink<StdoutSink>, "StdoutSink must satisfy OutputSink concept");

}  // namespace me
