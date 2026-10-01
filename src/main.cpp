#include <unistd.h>

#include "engine/run.hpp"
#include "optimised_book/optimised_order_book.hpp"

// The deliverable: reads order requests from stdin, writes trades and order
// updates to stdout, and reports invalid input on stderr.
int main() {
  me::configure_process();
  return me::run_engine<me::OptimisedOrderBook<>>(STDIN_FILENO, me::is_stream(STDIN_FILENO));
}
