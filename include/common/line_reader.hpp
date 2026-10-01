#pragma once

// Reads a file descriptor in large blocks and hands out its lines as views into
// the block, so input is never copied line by line (no std::string per line, no
// stream extraction). One read(2) per buffer-full of input.
//
//   buffer_:  [ ...lines already handed out... | begin_ ... end_ | free ]
//
// next() returns the next line from [begin_, end_) and never reads by itself:
// when no complete line is buffered, it moves the unfinished line (if any) to
// the front of the buffer and returns NeedsInput, and the caller calls fill(),
// whose read(2) may wait. The caller can therefore act before every read that
// may wait, e.g. flush the responses to the requests it has already processed.
// A line that does not fit in the buffer (more than max_line_length() bytes)
// is skipped up to its '\n' and reported as TooLong, so no input can make the
// reader allocate or fail.
//
// A view returned by next() is valid until the next call to next() or fill().

#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace me {

class LineReader {
 public:
  static constexpr std::size_t kDefaultBufferSize = 64 * 1024;

  enum class Status : std::uint8_t {
    Line,        // `line` holds the next line, without its '\n'
    TooLong,     // a line longer than max_line_length() was skipped
    NeedsInput,  // no complete line is buffered: call fill(), which may wait
    End,         // end of input, or a read error (see read_error())
  };

  explicit LineReader(int fd, std::size_t buffer_size = kDefaultBufferSize)
      : fd_{fd}, size_{buffer_size}, buffer_{std::make_unique<char[]>(checked(buffer_size))} {}

  LineReader(const LineReader&) = delete;
  LineReader& operator=(const LineReader&) = delete;

  [[nodiscard]] Status next(std::string_view& line) noexcept {
    if (begin_ < end_) {
      char* const first = buffer_.get() + begin_;
      const auto* const newline = static_cast<const char*>(std::memchr(first, '\n', end_ - begin_));
      if (newline != nullptr) {
        const auto length = static_cast<std::size_t>(newline - first);
        begin_ += length + 1;
        if (skipping_) {  // the end of an overlong line
          skipping_ = false;
          return Status::TooLong;
        }
        line = std::string_view{first, length};
        return Status::Line;
      }
      if (skipping_ || (begin_ == 0 && end_ == size_)) {
        skipping_ = true;  // no '\n' in a full buffer: drop it and skip to the next '\n'
        begin_ = end_ = 0;
      } else if (begin_ > 0) {  // keep the unfinished line, at the front
        std::memmove(buffer_.get(), first, end_ - begin_);
        end_ -= begin_;
        begin_ = 0;
      }
    } else {
      begin_ = end_ = 0;
    }

    if (!at_end_) {
      return Status::NeedsInput;
    }
    if (skipping_) {
      skipping_ = false;
      return Status::TooLong;
    }
    if (end_ > begin_) {  // last line, without a final '\n'
      line = std::string_view{buffer_.get() + begin_, end_ - begin_};
      begin_ = end_;
      return Status::Line;
    }
    return Status::End;
  }

  // One read(2) into the free end of the buffer; call it after next() returned
  // NeedsInput. Waits until input is available, the input ends, or reading fails
  // (end and failure are then reported by next()). Retries on EINTR.
  void fill() noexcept {
    assert(end_ < size_ && "fill() is called only after next() returned NeedsInput");
    for (;;) {
      const ssize_t n = ::read(fd_, buffer_.get() + end_, size_ - end_);
      if (n > 0) {
        end_ += static_cast<std::size_t>(n);
        return;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0) {
        error_ = errno;
      }
      at_end_ = true;
      return;
    }
  }

  // Longest line (without its '\n') that next() can return.
  [[nodiscard]] std::size_t max_line_length() const noexcept { return size_ - 1; }

  // errno of a failed read(2), or 0. A failed read ends the input.
  [[nodiscard]] int read_error() const noexcept { return error_; }

 private:
  static std::size_t checked(std::size_t buffer_size) {
    if (buffer_size < 2) {
      throw std::invalid_argument("LineReader: buffer_size must be at least 2");
    }
    return buffer_size;
  }

  int fd_;
  std::size_t size_;
  std::unique_ptr<char[]> buffer_;
  std::size_t begin_{0};  // first byte not yet handed out
  std::size_t end_{0};    // one past the last byte read
  bool skipping_{false};  // inside a line longer than the buffer
  bool at_end_{false};
  int error_{0};
};

}  // namespace me
