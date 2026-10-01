#include <unistd.h>

#include "baseline/order_book.hpp"
#include "engine/run.hpp"

// Reference build with the baseline (std::map + std::deque) book. Not part of
// the deliverable: used by the benchmark script to check that both books
// produce identical output and to measure the difference between them.
int main() {
  me::configure_process();
  return me::run_engine<me::OrderBook>(STDIN_FILENO, me::is_stream(STDIN_FILENO));
}
