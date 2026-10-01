// Helper for check_fatal_errors.sh: the process setup of the executables, one
// line of output, then an allocation that no system can satisfy. The program
// must report it and exit with status 2 (me::exit_out_of_memory).
#include <cstddef>
#include <cstdio>
#include <new>

#include "engine/run.hpp"

int main() {
  me::configure_process();
  std::puts("before the failed allocation");
  static_cast<void>(std::fflush(stdout));
  void* never = ::operator new(std::size_t{1} << 62);  // 4 EiB
  ::operator delete(never);
  return 0;  // not reached
}
