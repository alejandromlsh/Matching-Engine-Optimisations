// Tests for LineReader: every way a line can fall across the buffer (split
// between reads, '\n' as the last byte of the buffer, no final '\n'), overlong
// lines, empty input and read errors. Input goes through a pipe, as from a
// shell, and is checked against a straightforward reference split. Also checks
// that run_engine() writes a response before it waits for more input.
#include <poll.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "baseline/order_book.hpp"
#include "common/line_reader.hpp"
#include "doctest.h"
#include "engine/run.hpp"

namespace {

using me::LineReader;

// What next() should return for `text` with a buffer of `buffer_size` bytes:
// each line, or "<too long>" for a line longer than buffer_size - 1 bytes.
std::vector<std::string> expected_lines(std::string_view text, std::size_t buffer_size) {
  std::vector<std::string> lines;
  while (!text.empty()) {
    const std::size_t newline = text.find('\n');
    const std::string_view line = text.substr(0, newline);
    lines.emplace_back(line.size() <= buffer_size - 1 ? std::string{line} : "<too long>");
    text.remove_prefix(newline == std::string_view::npos ? text.size() : newline + 1);
  }
  return lines;
}

// Everything next() returns for `text` written into a pipe, until End.
std::vector<std::string> read_all(const std::string& text, std::size_t buffer_size) {
  std::array<int, 2> fds{};
  REQUIRE(::pipe(fds.data()) == 0);
  // A writer thread, so inputs larger than the pipe's capacity cannot block.
  std::thread writer([&text, fd = fds[1]] {
    std::size_t done = 0;
    while (done < text.size()) {
      const ssize_t n = ::write(fd, text.data() + done, text.size() - done);
      if (n <= 0) {
        break;
      }
      done += static_cast<std::size_t>(n);
    }
    ::close(fd);
  });

  LineReader reader{fds[0], buffer_size};
  std::vector<std::string> lines;
  std::string_view line;
  for (;;) {
    const LineReader::Status status = reader.next(line);
    if (status == LineReader::Status::End) {
      break;
    }
    if (status == LineReader::Status::NeedsInput) {
      reader.fill();
      continue;
    }
    lines.emplace_back(status == LineReader::Status::Line ? std::string{line} : "<too long>");
  }
  CHECK(reader.read_error() == 0);
  writer.join();
  ::close(fds[0]);
  return lines;
}

}  // namespace

TEST_CASE("LineReader splits lines exactly, whatever the buffer size") {
  // Lines of many lengths, empty lines, CRLF, and no final '\n'.
  const std::string text =
      "0,1,0,10,100\n\n1,1\r\n0,2,1,5,99.5\n" + std::string(37, 'x') + "\n\n\nab\nlast line";
  for (std::size_t size = 2; size <= 64; ++size) {
    CAPTURE(size);
    CHECK(read_all(text, size) == expected_lines(text, size));
  }
  CHECK(read_all(text, LineReader::kDefaultBufferSize) == expected_lines(text, 1 << 16));
}

TEST_CASE("LineReader: a final '\\n' does not produce an extra empty line") {
  CHECK(read_all("a\nb\n", 8) == std::vector<std::string>{"a", "b"});
  CHECK(read_all("a\nb", 8) == std::vector<std::string>{"a", "b"});
  CHECK(read_all("\n", 8) == std::vector<std::string>{""});
}

TEST_CASE("LineReader skips an overlong line and continues with the next") {
  const std::string text = "ok1\n" + std::string(100, 'y') + "\nok2\n" + std::string(100, 'z');
  CHECK(read_all(text, 16) == std::vector<std::string>{"ok1", "<too long>", "ok2", "<too long>"});
  // The longest line that fits: buffer_size - 1 bytes.
  CHECK(read_all("abcdefg\nabcdefgh\n", 8) == std::vector<std::string>{"abcdefg", "<too long>"});
}

TEST_CASE("LineReader reads more input than one pipe holds") {
  std::string text;
  for (int i = 0; i < 20'000; ++i) {
    text += "0," + std::to_string(i + 1) + ",1,10,100.25\n";
  }
  const auto lines = read_all(text, LineReader::kDefaultBufferSize);
  REQUIRE(lines.size() == 20'000);
  CHECK(lines.front() == "0,1,1,10,100.25");
  CHECK(lines.back() == "0,20000,1,10,100.25");
}

TEST_CASE("LineReader: empty input ends at once; a read error ends it and is reported") {
  CHECK(read_all("", 8).empty());

  LineReader bad{-1, 8};
  std::string_view line;
  REQUIRE(bad.next(line) == LineReader::Status::NeedsInput);  // nothing read yet
  bad.fill();
  CHECK(bad.next(line) == LineReader::Status::End);
  CHECK(bad.read_error() == EBADF);
}

TEST_CASE("LineReader returns NeedsInput instead of reading, also after a partial line") {
  std::array<int, 2> fds{};
  REQUIRE(::pipe(fds.data()) == 0);
  LineReader reader{fds[0], 64};
  std::string_view line;
  CHECK(reader.next(line) == LineReader::Status::NeedsInput);  // empty buffer: nothing read yet

  // One read(2) brings a complete line and the start of the next one. next()
  // returns the complete line, then NeedsInput: it never waits by itself, so
  // the caller can flush before the read that completes the partial line.
  const std::string_view first = "a\nb";
  REQUIRE(::write(fds[1], first.data(), first.size()) == static_cast<ssize_t>(first.size()));
  reader.fill();
  REQUIRE(reader.next(line) == LineReader::Status::Line);
  CHECK(line == "a");
  CHECK(reader.next(line) == LineReader::Status::NeedsInput);  // "b" is incomplete

  const std::string_view rest = "c\n";
  REQUIRE(::write(fds[1], rest.data(), rest.size()) == static_cast<ssize_t>(rest.size()));
  reader.fill();
  REQUIRE(reader.next(line) == LineReader::Status::Line);
  CHECK(line == "bc");
  CHECK(reader.next(line) == LineReader::Status::NeedsInput);

  ::close(fds[1]);
  reader.fill();
  CHECK(reader.next(line) == LineReader::Status::End);
  ::close(fds[0]);
}

TEST_CASE("run_engine writes a response before waiting for the rest of a partial line") {
  std::array<int, 2> in{};
  std::array<int, 2> out{};
  REQUIRE(::pipe(in.data()) == 0);
  REQUIRE(::pipe(out.data()) == 0);
  int exit_code = -1;
  std::thread engine([&exit_code, in_fd = in[0], out_fd = out[1]] {
    exit_code = me::run_engine<me::OrderBook>(in_fd, /*flush_when_idle=*/true, out_fd);
  });

  // A trade, then the start of the next request, in one write: the input pipe
  // stays open, so the engine is about to wait for the rest of that line.
  const std::string_view chunk = "0,1,1,5,100\n0,2,0,5,100\n0,3,1";
  REQUIRE(::write(in[1], chunk.data(), chunk.size()) == static_cast<ssize_t>(chunk.size()));

  std::string received;
  const std::string expected = "2,5,100\n3,2\n3,1\n";
  std::array<char, 256> buf{};
  while (received.size() < expected.size()) {
    pollfd pfd{.fd = out[0], .events = POLLIN, .revents = 0};
    if (::poll(&pfd, 1, 2000) != 1) {  // not written within 2 s: the response is stuck
      break;
    }
    const ssize_t n = ::read(out[0], buf.data(), buf.size());
    if (n <= 0) {
      break;
    }
    received.append(buf.data(), static_cast<std::size_t>(n));
  }
  CHECK(received == expected);  // read while the input is still open

  const std::string_view end_of_line = ",5,100\n";
  REQUIRE(::write(in[1], end_of_line.data(), end_of_line.size()) ==
          static_cast<ssize_t>(end_of_line.size()));
  ::close(in[1]);
  engine.join();
  CHECK(exit_code == 0);
  ::close(in[0]);
  ::close(out[1]);
  ::close(out[0]);
}

TEST_CASE("LineReader rejects a buffer that cannot hold a line") {
  CHECK_THROWS_AS(LineReader(0, 1), std::invalid_argument);
}
