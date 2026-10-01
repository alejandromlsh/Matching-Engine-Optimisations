#pragma once

// The stdin -> engine -> stdout loop. Shared by the application (src/main.cpp)
// and the baseline reference build (bench/main_baseline.cpp), so the two run
// exactly the same pipeline and differ only in the order book.

#include <sys/stat.h>
#include <unistd.h>

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <string_view>

#include "common/input_parser.hpp"
#include "common/line_reader.hpp"
#include "engine/matching_engine.hpp"

namespace me {

// True when the descriptor can pause between requests (terminal, pipe,
// socket), false for a regular file, which is read straight through.
[[nodiscard]] inline bool is_stream(int fd) noexcept {
  struct stat st {};

  return ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode);
}

// Exit status when memory runs out (0: success; 1: reading or writing failed).
inline constexpr int kExitOutOfMemory = 2;

// Installed with std::set_new_handler, so operator new calls it when an
// allocation fails: at startup (the book's preallocated arrays) or while
// trading (the ladder's fallback map, for prices outside its window). It
// reports the failure and ends the process at once: nothing is thrown or
// unwound, and responses still in the output buffer are not written. Only
// write(2) and _Exit, which need no memory.
[[noreturn]] inline void exit_out_of_memory() noexcept {
  constexpr std::string_view kMessage = "Error: fatal: out of memory\n";
  if (::write(STDERR_FILENO, kMessage.data(), kMessage.size()) < 0) {
    // nothing more can be done
  }
  std::_Exit(kExitOutOfMemory);
}

// Process-wide setup shared by both executables:
// - SIGPIPE is ignored, so that writing to a closed pipe (e.g. `| head`) is
//   reported by StdoutSink as a write error instead of silently killing the process;
// - a failed allocation ends the program with a clear message and exit status 2
//   (exit_out_of_memory) instead of an uncaught std::bad_alloc and an abort.
inline void configure_process() noexcept {
  static_cast<void>(std::signal(SIGPIPE, SIG_IGN));
  static_cast<void>(std::set_new_handler(exit_out_of_memory));
}

// Reads requests from `in_fd` in blocks of LineReader::kDefaultBufferSize,
// splits them into lines in place and runs them through a MatchingEngine built
// on `Book`, writing to `out_fd`. Returns the process exit code (1 if reading or
// writing failed).
//
// Output is buffered in 64 KiB blocks. With flush_when_idle (a terminal or a
// pipe), it is also flushed before every read that may wait for input, which
// includes a read that only completes a partial line, so each response appears
// as soon as its request has arrived. Reading a regular file, blocks are written
// full. Processing stops early once writing has failed (e.g. the reader is gone).
template <typename Book>
int run_engine(int in_fd, bool flush_when_idle = false, int out_fd = STDOUT_FILENO) {
  MatchingEngine<Book> engine{StdoutSink{out_fd}};
  LineReader reader{in_fd};
  InboundMessage msg;
  std::string_view line;
  bool at_end = false;
  while (!at_end) {
    switch (reader.next(line)) {
      case LineReader::Status::Line:
        if (InputParser::parse_line(line, msg)) {
          engine.process(msg);
        }
        break;
      case LineReader::Status::NeedsInput:
        // Every complete request read so far has been processed: publish the
        // responses before a read that may wait.
        if (flush_when_idle) {
          engine.flush();
        }
        // A failed flush must stop the loop before fill(), which could otherwise
        // block indefinitely waiting for input after stdout has already failed.
        if (!engine.sink().failed()) {
          reader.fill();
        }
        break;
      case LineReader::Status::TooLong:
        std::cerr << "Error: line longer than " << reader.max_line_length() << " bytes, skipped\n";
        break;
      case LineReader::Status::End:
        at_end = true;
        break;
    }
    if (engine.sink().failed()) [[unlikely]] {
      break;
    }
  }
  engine.flush();
  if (reader.read_error() != 0) {
    std::cerr << "Error: read from input failed: " << std::strerror(reader.read_error()) << '\n';
    return 1;
  }
  return engine.sink().failed() ? 1 : 0;
}

}  // namespace me
