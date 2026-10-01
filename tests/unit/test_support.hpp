#pragma once

// Helpers shared by the unit tests.

#include <iostream>
#include <sstream>
#include <streambuf>
#include <string>

namespace me::testing {

// Redirects std::cerr into a string for the lifetime of the object, so tests
// can check the engine's error messages exactly (and a passing run prints none).
class CerrCapture {
 public:
  CerrCapture() : old_(std::cerr.rdbuf(buffer_.rdbuf())) {}

  ~CerrCapture() { std::cerr.rdbuf(old_); }

  CerrCapture(const CerrCapture&) = delete;
  CerrCapture& operator=(const CerrCapture&) = delete;

  [[nodiscard]] std::string str() const { return buffer_.str(); }

 private:
  std::ostringstream buffer_;
  std::streambuf* old_;
};

}  // namespace me::testing
