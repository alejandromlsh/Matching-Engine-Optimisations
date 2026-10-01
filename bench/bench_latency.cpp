// Per-message latency benchmark for the order books.
//
//   bench_latency DATASET [all|optimised|stdmap|baseline]     (default: all)
//
//   optimised  the application's book (FlatHashMap index, TickLadder)
//   stdmap     the same book with the std::map price ladder (StdMapLadder)
//   baseline   the reference book (std::map + std::deque + std::unordered_map)
//
// Measures the time of each MatchingEngine::process() call, i.e. of the
// matching logic and the order book only:
//   - the dataset is read and parsed before timing starts, so file reading and
//     parsing are not measured;
//   - events go to a sink that only counts trades, so output formatting and
//     writing are not measured;
//   - stderr is disabled while the engine runs, so rejected requests cost a
//     failed stream insertion instead of a write.
//
// Two passes per book, each with a fresh engine:
//   1. classification: for every message, record its operation type (add that
//      rests, add that trades, cancel, rejected) and the number of trades;
//   2. timing: process the same messages again and time each one with the CPU
//      timestamp counter. Nothing else happens between the two timestamps.
// Both passes are deterministic, so pass 1 describes exactly what pass 2 does.
//
// Output: one Markdown table per book with p50 ... p99.99 and max per
// operation type, in nanoseconds. The TSC frequency is calibrated against
// std::chrono::steady_clock; the timer's own overhead is measured and
// subtracted. Pin the process to one core (taskset -c N) for stable results.

#include <x86intrin.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "baseline/order_book.hpp"
#include "common/input_parser.hpp"
#include "common/types.hpp"
#include "containers/std_map_ladder.hpp"
#include "engine/matching_engine.hpp"
#include "optimised_book/optimised_order_book.hpp"

namespace {

using namespace me;

using OptimisedStdMapLadderBook =
    OptimisedOrderBook<FlatHashMap<OrderId, SlabPool<OrderNode>::Index>, StdMapLadder>;

// Satisfies OutputSink with the least possible work: counts trades only.
struct CountingSink {
  std::uint64_t trades{0};

  void on_trade(Quantity /*quantity*/, Price /*price*/) noexcept { ++trades; }

  void on_order_fully_filled(OrderId /*order_id*/) noexcept {}

  void on_order_partially_filled(OrderId /*order_id*/, Quantity /*remaining*/) noexcept {}

  void flush() noexcept {}
};

static_assert(OutputSink<CountingSink>);

enum class Op : std::uint8_t { AddRests, AddTrades, Cancel, Rejected, Count };
constexpr std::array<const char*, static_cast<std::size_t>(Op::Count)> kOpNames{
    "Add, no match (rests)", "Add, matches", "Cancel", "Rejected (duplicate id, unknown cancel)"};

// Serialised timestamps: the lfence pairs keep the measured code from being
// reordered across the reads of the counter.
inline std::uint64_t tsc_begin() noexcept {
  _mm_lfence();
  const std::uint64_t t = __rdtsc();
  _mm_lfence();
  return t;
}

inline std::uint64_t tsc_end() noexcept {
  std::uint32_t aux = 0;
  const std::uint64_t t = _rdtscp(reinterpret_cast<unsigned int*>(&aux));
  _mm_lfence();
  return t;
}

// Smallest observed cost of an empty timed region, subtracted from every sample.
std::uint64_t timer_overhead() {
  std::uint64_t best = UINT64_MAX;
  for (int i = 0; i < 100'000; ++i) {
    const std::uint64_t t0 = tsc_begin();
    const std::uint64_t t1 = tsc_end();
    best = std::min(best, t1 - t0);
  }
  return best;
}

// TSC ticks per nanosecond, measured over 200 ms of wall time.
double tsc_ticks_per_ns() {
  using clock = std::chrono::steady_clock;
  const auto w0 = clock::now();
  const std::uint64_t t0 = tsc_begin();
  while (clock::now() - w0 < std::chrono::milliseconds(200)) {
  }
  const std::uint64_t t1 = tsc_end();
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - w0).count();
  return static_cast<double>(t1 - t0) / static_cast<double>(ns);
}

std::vector<InboundMessage> load(const std::string& path) {
  std::ifstream in(path);
  if (!in) {
    std::cerr << "error: cannot open " << path << '\n';
    std::exit(1);
  }
  std::vector<InboundMessage> messages;
  std::string line;
  InboundMessage msg;
  std::ostringstream ignored_errors;  // malformed lines are simply skipped
  while (std::getline(in, line)) {
    if (InputParser::parse_line(line, msg, ignored_errors)) {
      messages.push_back(msg);
    }
  }
  return messages;
}

// Disables std::cerr for its lifetime (the engine reports rejections there).
class MuteCerr {
 public:
  MuteCerr() : old_(std::cerr.rdbuf(nullptr)) {}

  ~MuteCerr() {
    std::cerr.rdbuf(old_);
    std::cerr.clear();
  }

  MuteCerr(const MuteCerr&) = delete;
  MuteCerr& operator=(const MuteCerr&) = delete;

 private:
  std::streambuf* old_;
};

struct Classification {
  std::vector<Op> op;
  std::vector<std::uint32_t> trades;
};

template <typename Book>
Classification classify(std::span<const InboundMessage> messages) {
  Classification c;
  c.op.resize(messages.size());
  c.trades.resize(messages.size());
  auto engine = std::make_unique<MatchingEngine<Book, CountingSink>>();
  MuteCerr mute;
  for (std::size_t i = 0; i < messages.size(); ++i) {
    const InboundMessage& msg = messages[i];
    const std::uint64_t before = engine->sink().trades;
    if (const auto* add = std::get_if<AddOrderRequest>(&msg)) {
      const bool duplicate = engine->book().contains(add->order_id);
      engine->process(msg);
      const std::uint64_t trades = engine->sink().trades - before;
      c.trades[i] = static_cast<std::uint32_t>(trades);
      c.op[i] = duplicate ? Op::Rejected : (trades > 0 ? Op::AddTrades : Op::AddRests);
    } else {
      const auto& cancel = std::get<CancelOrderRequest>(msg);
      const bool known = engine->book().contains(cancel.order_id);
      engine->process(msg);
      c.op[i] = known ? Op::Cancel : Op::Rejected;
    }
  }
  return c;
}

template <typename Book>
std::vector<std::uint64_t> time_each(std::span<const InboundMessage> messages,
                                     std::uint64_t overhead) {
  std::vector<std::uint64_t> ticks(messages.size());
  auto engine = std::make_unique<MatchingEngine<Book, CountingSink>>();
  MuteCerr mute;
  for (std::size_t i = 0; i < messages.size(); ++i) {
    const std::uint64_t t0 = tsc_begin();
    engine->process(messages[i]);
    const std::uint64_t t1 = tsc_end();
    const std::uint64_t elapsed = t1 - t0;
    ticks[i] = elapsed > overhead ? elapsed - overhead : 0;
  }
  return ticks;
}

double percentile(const std::vector<double>& sorted, double p) {
  if (sorted.empty()) {
    return 0.0;
  }
  const auto rank =
      static_cast<std::size_t>(p / 100.0 * static_cast<double>(sorted.size() - 1) + 0.5);
  return sorted[std::min(rank, sorted.size() - 1)];
}

// A percentile is printed only if there are enough samples for it to differ
// from the maximum: p99.9 needs 1,000 samples, p99.99 needs 10,000.
std::string cell(const std::vector<double>& sorted, double p, std::size_t min_samples) {
  if (sorted.size() < min_samples) {
    return "-";
  }
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.0f", percentile(sorted, p));
  return buf;
}

void print_row(const char* name, std::vector<double> ns) {
  if (ns.empty()) {
    return;
  }
  std::sort(ns.begin(), ns.end());
  std::printf("| %s | %zu | %s | %s | %s | %s | %s | %.0f |\n", name, ns.size(),
              cell(ns, 50, 1).c_str(), cell(ns, 90, 10).c_str(), cell(ns, 99, 100).c_str(),
              cell(ns, 99.9, 1'000).c_str(), cell(ns, 99.99, 10'000).c_str(), ns.back());
}

template <typename Book>
void run(const char* book_name, std::span<const InboundMessage> messages, std::uint64_t overhead,
         double ticks_per_ns) {
  const Classification c = classify<Book>(messages);
  const std::vector<std::uint64_t> ticks = time_each<Book>(messages, overhead);

  constexpr auto kOps = static_cast<std::size_t>(Op::Count);
  std::array<std::vector<double>, kOps> by_op;
  std::vector<double> per_trade;  // matching adds: time divided by the number of trades
  std::vector<double> all;
  all.reserve(messages.size());
  for (std::size_t i = 0; i < messages.size(); ++i) {
    const double ns = static_cast<double>(ticks[i]) / ticks_per_ns;
    by_op[static_cast<std::size_t>(c.op[i])].push_back(ns);
    all.push_back(ns);
    if (c.op[i] == Op::AddTrades) {
      per_trade.push_back(ns / c.trades[i]);
    }
  }

  std::printf("\n#### %s\n\n", book_name);
  std::printf("| Operation | Count | p50 ns | p90 ns | p99 ns | p99.9 ns | p99.99 ns | max ns |\n");
  std::printf("|---|---|---|---|---|---|---|---|\n");
  for (std::size_t op = 0; op < kOps; ++op) {
    print_row(kOpNames[op], by_op[op]);
  }
  print_row("Add, matches: per trade", std::move(per_trade));
  print_row("All messages", std::move(all));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s DATASET [all|optimised|stdmap|baseline]\n", argv[0]);
    return 1;
  }
  const std::string path = argv[1];
  const std::string_view which = argc > 2 ? std::string_view{argv[2]} : std::string_view{"all"};
  if (which != "all" && which != "optimised" && which != "stdmap" && which != "baseline") {
    std::fprintf(stderr, "error: book must be all, optimised, stdmap or baseline\n");
    return 1;
  }

  const std::vector<InboundMessage> messages = load(path);
  const std::uint64_t overhead = timer_overhead();
  const double ticks_per_ns = tsc_ticks_per_ns();

  const std::string_view name = std::string_view{path}.substr(path.find_last_of('/') + 1);
  std::printf("\n### %.*s\n\n", static_cast<int>(name.size()), name.data());
  std::printf("%zu messages; TSC %.3f GHz (calibrated), timer overhead %llu ticks subtracted.\n",
              messages.size(), ticks_per_ns, static_cast<unsigned long long>(overhead));

  if (which == "all" || which == "optimised") {
    run<OptimisedOrderBook<>>("Optimised book (tick ladder)", messages, overhead, ticks_per_ns);
  }
  if (which == "all" || which == "stdmap") {
    run<OptimisedStdMapLadderBook>("Optimised book with std::map ladder", messages, overhead,
                                   ticks_per_ns);
  }
  if (which == "all" || which == "baseline") {
    run<OrderBook>("Baseline book", messages, overhead, ticks_per_ns);
  }
  return 0;
}
