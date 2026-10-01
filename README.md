# Matching Engine

A single-threaded, in-memory limit order book and matching engine in C++20 for Linux. 

The program reads order requests (add, cancel) from stdin, matches them by price-time priority, and writes trades and order updates to stdout. Invalid input is reported on stderr and processing continues.

Two order books sit behind the same matching engine:

- a **baseline** book built from standard containers (`std::map` of `std::deque` levels, `std::unordered_map` index), written first as a reference that is easy to check;
- an **optimised** book, used by the application: slab pools, intrusive FIFO levels, an open-addressing hash index and a tick-indexed price ladder with a bitmap. For prices inside the ladder's window, queue and ladder operations take constant time, index operations take expected constant time, and no memory is allocated per order.

Every dataset is run through three executables (the application, the same program without huge pages, and the baseline), and their stdout and stderr must be identical byte for byte.

Summary of the results (1,000,000 messages, in my laptop AMD Ryzen AI 9 HX 370, best of 7 runs; details in [Results](#results)): the optimised book is 25× faster than the baseline on deep queues (874 → 34 ms), 5.0× on wide books (325 → 65 ms; 3.6× in CPU cycles) and 2.0× on a realistic mix (81 → 41 ms).

---

## Contents

1. [Build and run](#build-and-run)
2. [Input, output and errors](#input-output-and-errors)
3. [Design](#design)
4. [Performance of the three request paths](#performance-of-the-three-request-paths)
5. [Testing and verification](#testing-and-verification)
6. [Benchmarks](#benchmarks)
7. [Results](#results)
8. [Design trade-offs](#design-trade-offs)
9. [Production-level enhancements](#production-level-enhancements)
10. [Project layout and history](#project-layout-and-history)

---

## Build and run

Requirements: Linux on x86-64, CMake ≥ 3.20, a C++20 compiler and standard library (tested with GCC 13.3 and GCC 15), Python 3 for the dataset generator. No third-party libraries are used; the tests use [doctest](https://github.com/doctest/doctest), included as `tests/doctest.h`.

```bash
cmake -S . -B build            # Release (-O3 -march=native) is the default build type
cmake --build build -j
./build/matching_engine < tests/data/spec_example.in
ctest --test-dir build --output-on-failure
```

The example from the assignment prints on stdout:

```
2,2,1025
4,1000008,1
3,1000005
2,1,1025
3,1000008
4,1000007,4
```

and on stderr, for the `BADMESSAGE` line: `Error: invalid or unknown msg_type token 'BADMESSAGE'`.

### Manual session

Run the engine without redirecting stdin, then enter one request per line:

```bash
./build/matching_engine
```

For example:

```text
0,1,1,5,100
0,2,0,5,100
```

The second order crosses the first, so the program immediately prints:

```text
2,5,100
3,2
3,1
```

Press `Ctrl-D` on an empty line to signal end-of-file and exit. Successful cancels do not produce stdout; invalid requests produce an error on stderr.

Output is written in 64 KiB blocks. When stdin is a terminal or a pipe, it is also flushed before every read that may wait for input, including a read that only completes a partial line, so each response appears as soon as its request has arrived. In a terminal, error messages (stderr is unbuffered) can appear before the trades of earlier lines; redirected to files, each stream is in order.

| Target | Purpose |
|---|---|
| `matching_engine` | The application (optimised order book) |
| `matching_engine_baseline` | The same program with the baseline book, used to verify and benchmark the optimised one |
| `matching_engine_nothp` | The application with the huge-page request compiled out, for A/B measurements |
| `bench_latency` | Per-message latency percentiles of the books (see [Benchmarks](#benchmarks)) |
| `tests/unit_tests`, `tests/unit_tests_nothp` | Unit tests, with and without the huge-page request |

Build options:

- `-march=native` tunes the binary for the building CPU, so build on the machine you run on.
- `-DCMAKE_BUILD_TYPE=Debug` gives `-O0 -g3` with asserts on.
- `-DME_HUGE_PAGES=OFF` compiles the huge-page request out of every target.
- `-DME_SANITIZE=ON` builds every target with AddressSanitizer and UndefinedBehaviorSanitizer; any memory error or undefined behaviour then aborts the program, so `ctest` fails on it:

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DME_SANITIZE=ON
cmake --build build-asan -j && ctest --test-dir build-asan --output-on-failure
```

---

## Input, output and errors

### Messages

| Direction | Message | Format |
|---|---|---|
| in | AddOrderRequest | `0,orderid,side,quantity,price` (side 0 = buy, 1 = sell) |
| in | CancelOrderRequest | `1,orderid` |
| out | TradeEvent | `2,quantity,price` (at the resting order's price) |
| out | OrderFullyFilled | `3,orderid` |
| out | OrderPartiallyFilled | `4,orderid,remaining_quantity` |

For every match the engine writes, in order: the trade, the aggressive order's status, the resting order's status. Matches are written in the order the resting orders were matched (best price first, oldest first within a price).

### Accepted values

These limits are implementation choices:

- **Order id:** a positive integer that fits in 64 bits. Ids must be unique among *resting* orders: an add with the id of a resting order is rejected before matching, so it can never trade against the order that owns the id, and an id can be used again once its order is filled or cancelled.
- **Quantity:** an integer from 1 to 4,294,967,295 (2³² − 1). Quantities are stored in 64 bits, so the total volume of a level cannot overflow within the book's capacity.
- **Price:** a decimal number with at most 4 decimal places (`1025`, `10.5`, `.25`) and an integer part up to 10⁹; more decimals are rejected rather than rounded. Prices are stored as fixed-point 64-bit integers (scale 10,000), so comparisons are exact, and are printed back in their shortest form (`10.50` is printed `10.5`). Negative prices are accepted, since some instruments (spreads, some futures) can trade below zero.
- Fields are separated by commas without spaces (`0, 1,0,10,100` is rejected). Leading and trailing whitespace of the line, including the `\r` of Windows line endings, is ignored, and empty lines are skipped silently.
- A line may be up to 65,535 bytes long (a valid request is under 80); a longer line is skipped with an error, without being stored.

### Errors

Problems fall into three classes:

- **Problems with the input** (malformed lines, duplicate ids, unknown cancels, overlong lines): reported on stderr; the line or request is skipped and processing continues.
- **Capacity limits** (book full, probe limit of the order index): reported; the order's remainder is rejected and processing continues. Trades the order made before stand.
- **Failures of the environment**, which stop the program: reading stdin or writing stdout fails (exit status 1), or memory runs out (exit status 2).

| Situation | stderr message |
|---|---|
| Unknown message type | `Error: invalid or unknown msg_type token 'BADMESSAGE'` |
| Bad order id (missing, zero, non-numeric, out of range) | `Error: invalid order_id token '...'` (`invalid cancel order_id token` for cancels) |
| Bad side | `Error: invalid side token '2'` |
| Bad quantity (zero, too large, non-numeric) | `Error: invalid quantity token '0'` |
| Bad price (non-numeric, more than 4 decimals, out of range, `5.`) | `Error: invalid price token '1.23456'` |
| Extra fields, trailing comma | `Error: unexpected extra token ...`, `Error: trailing comma: ...` |
| Add with the id of an order that is still resting | `Error: duplicate order id 1, order rejected` |
| Cancel of an id that is not resting (never added, filled, already cancelled) | `Error: cancel for unknown order id 77` |
| Book capacity reached (optimised book: 1,048,576 resting orders) | `Error: order book full, remaining quantity of order N rejected`. This can only happen to an order that has not traded: a remainder left after a trade means that trade fully filled a resting order, which freed a slot |
| The order index cannot place the id within its probe-distance limit (only for ids chosen to collide) | `Error: order index probe limit reached, remaining quantity of order N rejected` |
| Line longer than 65,535 bytes | `Error: line longer than 65535 bytes, skipped` |
| Reading stdin fails | `Error: read from input failed: ...`, exit status 1 |
| Writing to stdout fails, including a closed pipe such as `\| head` (SIGPIPE is ignored, so the error is reported instead of the process being killed) | `Error: write to output failed: ...`, exit status 1; processing stops |
| Out of memory, at startup (the optimised book's ≈ 96 MiB) or while trading (only a price outside the tick ladder's window allocates) | `Error: fatal: out of memory`, exit status 2. Responses still in the output buffer (up to 64 KiB) are not written; see [Design trade-offs](#design-trade-offs) |

Exit status: 0 on success, including any number of rejected lines or requests; 1 if reading stdin or writing stdout failed; 2 if memory ran out.

---

## Design

```
 stdin
   │  LineReader: read(2) in 64 KiB blocks, lines handed out in place
   │  (run_engine reports overlong lines and read errors) ─────────────► stderr
   ▼
┌───────────────┐   malformed lines
│  InputParser  │ ───────────────────────────────────────────► stderr
└──────┬────────┘
       │ InboundMessage = std::variant<AddOrderRequest, CancelOrderRequest>
       ▼
┌──────────────────────────────┐   duplicate id, unknown cancel,
│ MatchingEngine<Book, Sink>   │   remainders that cannot rest ─────► stderr
│ (Book: OrderBookLike)        │
└──────┬───────────────────────┘
       │ best_bid/ask_price · fill_best_resting · add_resting_order · cancel_order
       ▼
┌──────────────────────────────────────────────────────────────┐
│ Book = OrderBook (baseline)  or  OptimisedOrderBook          │
│   bids: price ladder, best = highest                         │
│   asks: price ladder, best = lowest                          │
│   price level: FIFO queue of orders (time priority)          │
│   order index: order id → where the order lives              │
└──────────────────────────────────────────────────────────────┘
       │ on_trade · on_order_fully_filled · on_order_partially_filled
       ▼
┌───────────────┐
│  StdoutSink   │ ── 64 KiB buffer, write(2) in large blocks ──► stdout
└───────────────┘
```

| Component | Responsibility |
|---|---|
| `LineReader` (`include/common/line_reader.hpp`) | Reads stdin with `read(2)` into a 64 KiB buffer and hands out each line as a `std::string_view` into it, found with `memchr`, so no line is copied. An unfinished line is moved to the front of the buffer and completed by the next read; a line longer than the buffer is skipped up to its `\n`. `next()` never reads by itself: when no complete line is buffered it returns `NeedsInput`, and the caller calls `fill()`, so the caller can act before every read that may wait |
| `InputParser` (`include/common/input_parser.hpp`) | Validates one line and converts it into a typed request, on `std::string_view` with `std::from_chars`: no allocation, no locale, no exceptions |
| `MatchingEngine<Book, Sink>` (`include/engine/matching_engine.hpp`) | The matching rules: while the incoming order crosses the best opposite price, trade with the oldest order there; rest any remainder; reject duplicates; report unknown cancels and remainders that cannot rest |
| Order book | Stores resting orders; answers best price, oldest order at the best price, and find-by-id |
| `StdoutSink` (`include/common/output_sink.hpp`) | Formats events straight into a 64 KiB buffer and writes it with `write(2)`, handling `EINTR`, `EAGAIN` and failures |
| `run_engine<Book>()` (`include/engine/run.hpp`) | The stdin → engine → stdout loop, shared by all executables: reports overlong lines and read errors, flushes the output on `NeedsInput` when stdin is a terminal or pipe (`is_stream()`), and stops when writing fails. The same header provides `configure_process()`, which `main` calls to ignore SIGPIPE and to install the out-of-memory handler |

`MatchingEngine` is a template over the book and the sink, not an interface with virtual functions. The matching logic exists once and is tested against every book; the compiler can inline the book's calls into the matching loop; and tests replace the sink with one that records events. Two C++20 concepts check both parameters at compile time: `OrderBookLike` (`include/common/book_types.hpp`: best bid and ask, `contains`, `add_resting_order` returning a `RestResult`, `fill_best_resting`, `cancel_order`, default construction) and `OutputSink` (`include/common/output_sink.hpp`).

### Baseline book (`include/baseline/`)

```
bids, asks : std::map<Price, PriceLevel>                  one red-black tree per side
PriceLevel : std::deque<Order> + total volume             FIFO: push_back, fill at front()
index      : std::unordered_map<OrderId, {price, side}>
```

Simple and easy to check. Its costs are in the cancel (the order is found by scanning its level's deque, and erasing it shifts the elements around it), a heap allocation for every order and every new level, and pointer chasing through the tree.

### Optimised book (`include/optimised_book/`, `include/containers/`, `include/memory/`)

```
orders_    SlabPool<OrderNode>            1,048,576 slots × 32 B   32 MiB
levels_    SlabPool<IntrusivePriceLevel>  1,048,576 slots × 24 B   24 MiB
index_     FlatHashMap<OrderId, node>     2^21 buckets × 16 B      32 MiB
bids_      TickLadder<Side::Buy>          2^20 slots × 4 B + bitmap ≈ 4.1 MiB
asks_      TickLadder<Side::Sell>         2^20 slots × 4 B + bitmap ≈ 4.1 MiB
```

```cpp
struct OrderNode {                 // 32 bytes: two nodes per 64-byte cache line
  OrderId  order_id;
  Quantity quantity;
  uint32_t prev_order, next_order; // FIFO links, as pool indices
  uint32_t level_idx;              // the level this order rests in
  Side     side;                   // + 3 bytes of explicit padding
};                                 // the price is stored once, in the level

struct IntrusivePriceLevel {       // 24 bytes
  Price    price;
  Quantity total_volume;
  uint32_t head_order_idx;         // oldest order: matched first
  uint32_t tail_order_idx;         // newest order: insertion point
};
```

Each part addresses a cost measured in the baseline:

1. **Intrusive doubly linked FIFO per level.** Each order stores the indices of its neighbours, and the level stores only head and tail, so appending, removing the head and removing an order from the middle are O(1), with no search and no shifting.
2. **Slab pools** (`include/memory/slab_pool.hpp`). Orders and levels live in two contiguous arrays allocated once. A free slot is taken from, and returned to, a free list threaded through the free slots themselves (a `union` of payload and next-free index), in O(1). Links are 32-bit indices, which keeps a node at 32 bytes. When the order pool is full, `add_resting_order` returns `RestResult::BookFull` and leaves the book unchanged. The level pool has the same capacity, and every live level holds at least one order, so it cannot run out first.
3. **Order index: open-addressing hash map** (`include/containers/flat_hash_map.hpp`). Order id → node index in one flat array of 16-byte buckets, with Robin Hood linear probing and backward-shift deletion (no tombstones, so the table does not degrade under insert/cancel churn), sized for a load factor ≤ 0.5 and never rehashed. Lookups take expected constant time; an insert or an erase can also shift the run of neighbouring buckets, which at this load is usually a few buckets. A cancel uses `take()`, which finds and removes in one probe sequence. The home bucket is the order id with its high bits xor-folded into the low bits: ids are mostly increasing, so the orders resting at any moment sit in a narrow, cache-hot band of the table, while ids that differ only in their high bits are still spread. A scrambling hash (splitmix64) measured slower, because it scatters consecutive ids over the whole table. Ids chosen to collide can reach the probe-distance limit; the insert then fails cleanly with `RestResult::IndexFull`.
4. **Price ladder: tick-indexed array with a bitmap** (`include/containers/tick_ladder.hpp`). The level at a price is found by arithmetic, `slots[price − base]`, instead of a tree search. A three-level bitmap (1 bit per slot, then 1 bit per 64-bit word, then 1 bit per word of that) records which slots hold a level, so when the best level empties, the next one is found with a few `std::countr_zero` / `std::countl_zero` instructions, at most a handful of word reads whatever the gap. The window covers 2²⁰ consecutive price units (±52.4 currency units around the first price seen). Prices outside it go to a `std::map` fallback, with O(log F) operations for F such levels, so every accepted price is handled correctly; the best price is the better of the window's and the fallback's.
5. **No per-order allocation.** Inside the window, adding, filling and cancelling orders use only the preallocated arrays. The fallback map is the only structure that allocates while trading.
6. **Transparent huge pages** (`include/memory/huge_page_array.hpp`). The pools, the hash table and the ladders' slot arrays are allocated 2 MiB-aligned, rounded to whole 2 MiB pages, and marked with `madvise(MADV_HUGEPAGE)` *before* they are first written, because the kernel chooses the page size at the first touch. This is a request: with `/sys/kernel/mm/transparent_hugepage/enabled` set to `always` or `madvise` (Ubuntu's default) the 96 MiB are backed by 48 huge pages; with `never`, or if the aligned allocation fails, the arrays use ordinary memory. Arrays below 2 MiB (the bitmaps) use ordinary allocation. All the arrays are written in the constructor, so they cause no page faults while trading.

Both containers are template parameters of the book, constrained by two concepts (`OrderIndexMap`, `PriceLadder`, in `include/optimised_book/container_concepts.hpp`). `StdMapLadder` (`std::map`) implements the ladder concept: the book-level tests run every case on the optimised book with each ladder, and `bench_latency` measures both. `StdHashMap` (`std::unordered_map`) implements the index concept, which the tests check at compile time; `FlatHashMap` itself is tested against `std::unordered_map` directly.

---

## Performance of the three request paths

L = number of price levels on one side, N = number of orders at one price level, k = number of resting orders an incoming order trades with, F = number of levels outside the ladder's window (zero in all benchmark datasets). Hash operations are expected O(1); in the optimised index an insert or erase can also shift a short run of buckets.

| Operation | Baseline | Optimised |
|---|---|---|
| **Does an add match?** Compare with the best opposite price | O(1): `map.begin()` | O(1): cached best slot |
| Duplicate-id check (every add) | Hash lookup | Hash lookup |
| Each fill with the best resting order | O(1): `deque.front()` | O(1): level head |
| **Remove a filled order** | O(1) `pop_front` + hash erase; amortised O(1) `map.erase(begin)` if the level empties | O(1) unlink + hash erase + slot release; if the level empties, clear its slot and find the next best level in the bitmap (a bounded number of word reads) |
| Rest the unfilled remainder | O(log L) `try_emplace` + amortised O(1) `push_back` + hash insert, with heap allocations | Pool slot + ladder slot + append + hash insert, no allocation inside the window |
| **Remove a cancelled order** | Hash lookup + O(log L) level lookup + **O(N) scan and erase in the deque** | Hash `take` + **O(1) unlink** + slot release; ladder update if the level empties |

Outside the window, ladder operations are O(log F).

- **Does an add match?** The best price of each side is cached, so the test is one comparison. An aggressive order that crosses costs O(k): each trade takes the head of the best level, and k is also the amount of output it must produce.
- **Removing filled orders.** A filled resting order is always the head of the best level. The optimised book unlinks it, returns the node to the pool without calling the allocator, and moves no other order.
- **Removing cancelled orders.** This is where the two books differ most, and the path the design optimises first, because on real venues most orders are cancelled rather than filled. The baseline scans the queue, which is cheap when queues are short but costs thousands of elements per cancel on the `deep` dataset; the optimised book unlinks the order wherever it is in the queue.

What the optimised book pays instead is memory: about 96 MiB reserved and written at startup, and a fixed capacity of 1,048,576 resting orders (see [Design trade-offs](#design-trade-offs)).

---

## Testing and verification

`ctest --test-dir build --output-on-failure` runs seven tests:

| Test | What it runs |
|---|---|
| `unit_tests`, `unit_tests_nothp` | The doctest suite, built with and without the huge-page request, so both allocation routes are exercised |
| `datasets_matching_engine`, `datasets_matching_engine_nothp`, `datasets_matching_engine_baseline` | The hand-written datasets against each executable |
| `check_datasets_selftest` | The dataset checker itself |
| `fatal_errors` | Out of memory reported with exit status 2 (not built with `ME_SANITIZE`, whose sanitizers reserve far more address space than the test's limit) |

### 1. Unit tests (`tests/unit/`)

The book-level tests are templates instantiated for three books: the baseline, the optimised book, and the optimised book with the `std::map` ladder, so a difference between the last two would point at the tick ladder. All tests capture stderr (`test_support.hpp`) and check the exact error messages.

| File | What is checked |
|---|---|
| `test_matching_engine.cpp` | End-to-end scenarios on every book: a multi-level sweep (price priority, FIFO within a level, trades at the resting price, three messages per match); a remainder that rests and is filled later; cancel, repeated cancel, unknown cancel; malformed lines followed by normal processing. Also defines the doctest runner |
| `test_book_edge_cases.cpp` | Matching: the assignment example, prices outside the ladder's window on both sides, better price first even if newer, equal prices cross and a one-tick gap does not, a partially filled resting order keeps its place. Cancels at head, middle and tail; a level removed with its last order. Duplicate ids and id reuse. Capacity: a 2-slot pool (book full, slot reuse, trading while full) and a hash that sends every id to one bucket (probe-limit error after 255 orders). Parser limits, spaces inside fields, CRLF, empty lines. Shortest price formatting, `StdoutSink` output of several buffers read back through a pipe, failed writes. `SlabPool`. A `static_assert` that every book type in the tests satisfies `OrderBookLike` |
| `test_flat_hash_map.cpp` | Randomised comparison with `std::unordered_map` (20 seeds × 5 configurations, including a hash with only 16 home buckets and a nearly full table), with the invariants checked every 97 operations; wrap-around, erasing in the middle of a run, a full table, the probe-distance limit, power-of-two-strided ids from 2⁰ to 2⁴⁶ |
| `test_tick_ladder.cpp` | Randomised comparison with `StdMapLadder` on both sides, with prices near the first price, at both window edges and far outside it, and the bitmap invariants checked every 500 operations; removing the best level across gaps that climb every bitmap level; window edges, fallback map, negative prices |
| `test_huge_page_array.cpp` | Both allocation routes, 2 MiB alignment, initialisation, over-aligned types, size overflow, a throwing element constructor; an informational report of the kernel's actual backing (`AnonHugePages`) that never fails |
| `test_line_reader.cpp` | Every buffer size from 2 to 64 bytes against a reference split, so lines fall across reads in every possible way; empty lines, CRLF, no final `\n`, overlong lines, a read error, `NeedsInput` after a partial line; `run_engine` on a pipe must write a trade's output while the next line is still incomplete |

### 2. Datasets with expected output (`tests/data/`)

Each case is `name.in`, the expected stdout `name.out` and the expected stderr `name.err`. The expected outputs were worked out by hand from the matching rules. `tests/check_datasets.sh` requires every executable to reproduce both streams byte for byte and to exit with status 0, and reports a nonzero status or a signal next to the diffs. `tests/check_datasets_selftest.sh` runs the checker against two fakes that print exactly the expected streams but exit with status 1 or are killed by SIGSEGV; the checker must reject both.

| Dataset | What it shows |
|---|---|
| `spec_example` | The example from the assignment |
| `sweep_multiple_levels` | One order trading across two levels in FIFO order; the last resting order partially filled; a later order joins behind it |
| `partial_fill_both_sides` | Aggressive orders partially filled, resting, and filled later; trades at the resting price on both sides |
| `cancel_head_middle_tail` | Cancels at the middle, head and tail of one queue, a new order joining at the back, then a sweep showing the FIFO order |
| `cancel_empties_level` | A cancel removes a price level, so an order at that price no longer matches; a new order at a removed price |
| `duplicate_and_unknown_ids` | Duplicate id rejected without trading; cancels after fill and double cancels; an id reused after its order left the book |
| `malformed_input` | Every parser error from the [Errors](#errors) table (23 error lines), empty lines, whitespace and CRLF endings, then a valid trade. The file has Windows (CRLF) line endings on purpose; keep them when copying it |
| `price_formats` | `10`, `10.5`, `10.50`, `.5`, `10.0001`, `0010` and `-2.25` matched in price order and printed in shortest form; rejected forms (`10.`, 5 decimals, `+5`, `1e3`, `--1`) |

```bash
./build/matching_engine < tests/data/sweep_multiple_levels.in            # look at one case
tests/check_datasets.sh build/matching_engine                           # all cases, PASS/FAIL with diffs
```

To add a case, write `name.in`, `name.out` and `name.err`; `ctest` picks it up.

### 3. Differential testing at scale

`scripts/run_benchmarks.sh` runs the three executables on four 1M-message datasets. Before timing anything, it requires every one to exit with status 0 and the optimised builds to reproduce the baseline's stdout and stderr byte for byte; any failure stops the script. Both books share the same `MatchingEngine`, so this compares the books, not the matching rules; the rules are checked by the hand-written datasets and the unit tests.

### 4. A count check against an independent model

The dataset generator simulates its own price-time book in Python and predicts the number of trades and error lines; all three executables match it exactly. The check covers counts only, not prices, ids or the order of the output lines.

| Dataset (1M messages, seed 1) | Trades predicted | Output lines (3 per trade) | Error lines |
|---|---|---|---|
| `realistic` | 196,989 | 590,967 | 0 |
| `deep` | 65,826 | 197,478 | 0 |
| `wide` | 105,780 | 317,340 | 0 |
| `robustness` | 259,241 | 777,723 | 32,935 (20,061 unknown cancels + 9,888 bad lines + 2,986 duplicate ids) |

---

## Benchmarks

```bash
sudo sysctl kernel.perf_event_paranoid=1      # once per boot, to allow perf counters
RUNS=7 scripts/run_benchmarks.sh 1000000      # events per dataset (default 1,000,000)
```

The script builds the executables in Release (`build-release/`), generates the datasets once (cached in `bench_data/`; not included, 15–18 MB each, recreated deterministically from profile, size and seed), checks exit status and identical output, and writes `bench_results/report.md`. It times `matching_engine`, `matching_engine_nothp` (for an A/B comparison of huge pages in the same session) and `matching_engine_baseline`. The report records the kernel, the transparent-huge-page policy and the huge-page backing each executable received. Runs are pinned with `taskset` to the fastest core other than CPU 0 (override with `CPU=<n>`, disable with `CPU=none`); on a laptop, use the performance power profile.

| Profile | What it simulates | Book at the end | What it stresses |
|---|---|---|---|
| `realistic` | Prices on a 0.01 tick within 20 ticks of a drifting mid; 40% cancels, 10% aggressive orders | 2,169 orders in 69 levels | The common case |
| `deep` | Only 2 ticks either side of a fixed mid; 45% cancels | 32,916 orders in 5 levels (about 6,600 per level) | Cancels in the middle of long queues |
| `wide` | Prices on a 0.0001 tick within 5,000 ticks of mid; 35% cancels | 193,226 orders in 10,085 levels | The price ladder |
| `robustness` | `realistic` plus 2% unknown cancels, 1% malformed lines, 0.5% duplicate ids | 5,383 orders in 130 levels | Error handling (checked, not timed) |

One dataset can also be generated and timed by hand:

```bash
python3 scripts/generate_benchmark.py --profile deep -n 1000000 --seed 1 -o bench_data/deep_1000000_s1.txt
time ./build/matching_engine < bench_data/deep_1000000_s1.txt > /dev/null
taskset -c 1 ./build/bench_latency bench_data/deep_1000000_s1.txt            # all three books
```

### How it measures

- **Wall time** is measured around the whole process (`$EPOCHREALTIME` before and after): startup, reading and parsing, matching, formatting, output to `/dev/null`, exit. Each figure is the median, minimum and maximum of `RUNS` runs after a warm-up.
- **Startup** is measured the same way on empty input; *net ns/msg* subtracts the median startup of the same executable.
- **Hardware counters** come from `RUNS` separate `perf stat` runs (median). They cover the whole process, startup included.
- **Per message (`bench_latency`)**: the dataset is parsed before timing and events go to a sink that only counts trades, so only `MatchingEngine::process()` is timed, without input, formatting or output. A first pass records each message's type (add that rests, add that trades, cancel, rejected); a second pass, with a fresh engine, times every message with the TSC (`lfence; rdtsc` … `rdtscp; lfence`) minus the measured overhead of the timer. Percentiles are reported per operation type for three books: optimised, optimised with the `std::map` ladder, and baseline.

---

## Results

From `bench_results/report.md`: `RUNS=7 scripts/run_benchmarks.sh 1000000` on 6 October 2026, AMD Ryzen AI 9 HX 370 pinned to CPU 1 (Zen 5, max 5158 MHz, measured 5.0 GHz), GCC 13.3, Linux 7.0, transparent huge pages `madvise`, seed 1. The code was changed afterwards (separate error reasons for a remainder that cannot rest, interactive flushing, exit statuses, the out-of-memory handler, the C++ standard setting, comments); spot checks of the old and new binaries on the same datasets agreed within run-to-run noise, and re-running the command regenerates the report. Startup on empty input: optimised 7.2 ms, optimised without huge pages 18.9 ms, baseline 1.6 ms.

### End to end

| Profile | Book | Best ms (median) | net ns/msg (best) | cycles/msg | instr/msg | IPC | branch-miss/msg | L1d-miss/msg | page faults |
|---|---|---|---|---|---|---|---|---|---|
| realistic | optimised | 41.3 (56.4) | 34 | 201 | 759 | 3.78 | 1.5 | 5.9 | 298 |
| realistic | baseline | 81.4 (84.3) | 80 | 405 | 1,063 | 2.63 | 5.5 | 15.4 | 245 |
| deep | optimised | 34.4 (35.0) | 27 | 171 | 666 | 3.90 | 1.0 | 6.0 | 298 |
| deep | baseline | 873.5 (907.1) | 872 | 4,382 | 12,112 | 2.76 | 5.8 | 855.1 | 944 |
| wide | optimised | 65.3 (73.9) | 58 | 387 | 762 | 1.97 | 1.6 | 7.9 | 298 |
| wide | baseline | 324.7 (386.9) | 323 | 1,386 | 1,150 | 0.83 | 10.2 | 26.2 | 7,185 |

| Profile | Speed-up: best wall time | median wall time | cycles | instructions | L1d misses | branch misses |
|---|---|---|---|---|---|---|
| realistic | 1.97× | 1.49× | 2.02× | 1.40× | 2.6× | 3.7× |
| deep | 25.4× | 25.9× | 25.7× | 18.2× | 143× | 5.8× |
| wide | 4.98× | 5.24× | 3.58× | 1.51× | 3.3× | 6.4× |

How to read these numbers:

- The min–max ranges of the two books do not overlap on any profile, and instruction counts are identical from run to run.
- The best run shows the cost with the least interference from the rest of the machine; the median is closer to a typical run. The two differ most for `realistic`/optimised (41 against 56 ms), although `perf` counts the same work in every run (201 cycles per message, about 40 ms at 5.0 GHz), so the slower runs were mostly time spent off the CPU.
- `wide` is the most sensitive to the state of the machine, because it is bound by memory. In this session the baseline's runs spread from 325 to 499 ms (248 ms at best in an earlier session) and its IPC fell to 0.83, which enlarges the wall-time speed-up; the 3.6× in cycles is the more conservative figure.

### How each optimisation step contributed

Steps 1–3 were measured in an earlier development session with the same script and machine, so they are indicative rather than a controlled comparison:

| Step | realistic net ns/msg | deep net ns/msg | wide net ns/msg | wide cycles/msg | Startup |
|---|---|---|---|---|---|
| 1. Intrusive FIFO levels + slab pools (`std::unordered_map` index, `std::map` ladder) | 70 | 64 | 144 | 834 | 12.4 ms |
| 2. + open-addressing hash index | 58 | 48 | 118 | 682 | 19.1 ms |
| 3. + tick-indexed ladder with bitmap | 51 | 49 | 67 | 429 | 19.9 ms |

Step 1 removed the cost that dominated `deep` (the O(N) cancel scan). Step 2 removed a heap allocation per order and the division and pointer chase of each `std::unordered_map` lookup, which helped every profile. Step 3 removed the tree from the price ladder, which is what `wide` needed (−43% per message); `deep`, with 5 levels, gained nothing from it. Each step preallocates more memory (64, then 88, then 96 MiB), so startup grows.

**Step 4, transparent huge pages**, measured A/B in the session above (`matching_engine` against `matching_engine_nothp`):

| Profile | Huge pages | Best ms | net ns/msg | cycles/msg | instr/msg | page faults |
|---|---|---|---|---|---|---|
| realistic | on / off | 41.3 / 52.8 | 34 / 34 | 201 / 309 | 759 / 900 | 298 / 24,820 |
| deep | on / off | 34.4 / 49.9 | 27 / 31 | 171 / 256 | 666 / 807 | 298 / 24,819 |
| wide | on / off | 65.3 / 80.0 | 58 / 61 | 387 / 423 | 762 / 903 | 298 / 24,819 |

Startup falls from 18.9 to 7.2 ms: the 96 MiB arrive in 48 page faults of 2 MiB instead of about 24,500 of 4 KiB (the report shows 98,304 kB of `AnonHugePages` with the request, 0 without). The 141 instructions per message saved on every profile are the kernel's work for those faults, which `perf` counts as part of the run. Per message, the difference is within run-to-run noise (0–4 ns in this session; 9–16 ns on `wide` in earlier sessions), so huge pages are mainly a startup optimisation here. Including startup, the optimised book catches up with the baseline's 1.6 ms startup after roughly 7,000 messages on `deep`, 21,000 on `wide` and 123,000 on `realistic`.

**Step 5, block-wise input** (`LineReader` instead of `std::getline`), compared with the previous session on identical output: net cost per message fell from 51 to 34 ns on `realistic`, 42 to 27 on `deep` and 77 to 58 on `wide`. All three executables execute 177–178 fewer instructions per message, because they share the input path: the per-line `std::string` copy and stream extraction no longer happen.

### Per message (`bench_latency`)

Optimised book, p50 / p99 in ns:

| Request path | realistic | deep | wide |
|---|---|---|---|
| Add that rests (no match) | 20 / 40 | 20 / 40 | 30 / 110 |
| Add that trades, per trade (`process()` time ÷ number of trades) | 20 / 60 | 30 / 97 | 20 / 70 |
| Cancel | 20 / 30 | 20 / 200 | 110 / 321 |

The per-trade row divides the whole `process()` call of an add that trades (duplicate check, crossing checks, every fill, status events, and resting a remainder) by its number of trades, with one sample per incoming order; it is not a measurement of removing one filled order on its own.

The three books side by side, p50 / p99 / p99.99 in ns:

| Profile and operation | Optimised | Optimised, `std::map` ladder | Baseline |
|---|---|---|---|
| `deep`, cancel | 20 / 200 / 711 | 30 / 200 / 1,122 | 1,363 / 5,440 / 134,174 |
| `wide`, add that rests | 30 / 110 / 351 | 90 / 190 / 852 | 150 / 511 / 11,221 |
| `wide`, all messages | 30 / 260 / 631 | 90 / 281 / 1,583 | 220 / 972 / 55,124 |
| `realistic`, all messages | 20 / 60 / 361 | 30 / 70 / 291 | 50 / 130 / 571 |

Limits of these numbers:

- **Resolution.** The TSC on this CPU advances in steps of about 10 ns, so values of 20–40 ns are accurate to about ±10 ns.
- **Variation between sessions.** Cancels touch cold memory, so their tail moves with the state of the machine for every book: the cancel p50 on `wide` was 110, 120 and 551 ns for the three books in this session, against 40–50, 40 and 230 ns in the previous one, on the same engine code. Differences of this size between the two optimised books are not significant.
- **Maximum.** A single maximum is usually one interrupt or timer tick; p99.99 is the tail figure to quote. The baseline's 18 ms maximum on `wide` is most likely a rehash of its `std::unordered_map`.

### Why the gains appear

- **`deep`: less work.** With about 6,600 orders per level, every baseline cancel walks the deque to find the order: 12,112 instructions and 855 L1 misses per message, against 666 and 6.0 for the optimised book. The difference is not IPC (2.76 against 3.90): the baseline's scan is sequential, so the prefetcher keeps it fed, but it executes about 18× more instructions. The optimised cancel touches the node and its two neighbours, whatever the queue length.
- **`wide`: no tree, fewer mispredicted branches.** With 10,085 levels, every new level in a `std::map` is a walk of about 13 tree nodes with a data-dependent branch at each. When the tick ladder replaced it (step 3), branch misses fell from 5.9 to 1.7 per message, L1 misses from 12.7 to 8.4, and an add that rests went from 90 to 30 ns at p50. The remaining cost on `wide` is in cancels (110 ns at p50): 193,000 resting orders do not fit in the core's caches, so the hash bucket, the node, its neighbours and the level can each miss to L3 or memory.
- **`realistic`: memory and branches.** Queues are short, so the baseline's scan is cheap and the matching itself executes only about 15% fewer instructions (comparing the build without huge pages with the baseline, which share the input path). The gain comes from 2.6× fewer L1 misses (32-byte nodes in one contiguous pool instead of deque blocks and hash nodes spread over the heap) and 3.7× fewer branch misses. Inside the engine, a message takes 20–30 ns at p50 against 34 ns net end to end.
- **Page faults.** The baseline's page faults grow with the data (245 → 944 → 7,185) because it allocates while trading; the optimised book's stay at about 300, paid at startup.

---

## Design trade-offs

| Decision | Chosen | Alternative | Reasoning and cost |
|---|---|---|---|
| Orders within a level | Intrusive doubly linked list over a pool | `std::deque` or `std::vector` per level | O(1) cancel anywhere, no shifting, stable slots for the index. Cost: 8 bytes of links per order, and a long sweep follows links rather than contiguous memory |
| Order and level memory | Fixed-capacity slab pools, 32-bit indices | `new`/`delete` per object | No allocator calls or fragmentation, smaller nodes, predictable cost. Cost: a capacity fixed at construction (1,048,576 resting orders) |
| Level pool size | Same capacity as the order pool | A smaller pool | The level pool cannot fill before the order pool, with no extra check on the hot path. Cost: 24 MiB mostly unused in typical books |
| Order index | Open-addressing hash map, load ≤ 0.5 | `std::unordered_map`; array indexed by order id | No allocation per order, usually one cache line per lookup, no degradation under churn; ids are arbitrary 64-bit integers, so a direct array would have to cover the largest id. Cost: 32 MiB fixed |
| Index hash | Identity with high bits xor-folded in | splitmix64 | Mostly increasing ids stay in a cache-hot band of the table, and measured faster. Cost: no fixed hash resists keys chosen to collide; the insert then fails cleanly at the probe limit and the remainder is rejected |
| Price ladder | Tick-indexed array + 3-level bitmap, ±52.4 window, `std::map` fallback | `std::map`; sorted array | Find, insert and erase by arithmetic, a bounded next-best search, few and well-predicted branches; a sorted array would shift about half of 5,000 levels per insert on `wide`. Cost: 4.1 MiB per side regardless of the number of levels, a fixed slot unit of 0.0001 (a 0.01-tick instrument uses every 100th slot), and O(log F) outside the window |
| Startup | Write all preallocated memory in the constructor | Fault pages in lazily | These arrays cause no page faults while trading. Cost: ≈ 96 MiB and 7.2 ms at every start (18.9 ms without huge pages) |
| Page size | Transparent huge pages requested with `madvise` | 4 KiB pages; `MAP_HUGETLB` | 48 faults instead of about 24,800 at startup, and 16 TLB entries instead of about 8,000 for the hash table, with no system configuration. Cost: a hint the kernel may ignore (`never`), and on a fragmented machine the `defrag` policy can make startup compact memory |
| Allocation failure | Fail fast: a `std::set_new_handler` handler writes `Error: fatal: out of memory` with `write(2)` and exits with status 2 | Catch `std::bad_alloc` and unwind; or make `add_resting_order` exception-safe and continue | Nothing is thrown, caught or unwound, and the hot path is unchanged. Allocation happens only at startup and in the fallback map, so running out of memory means the process cannot work as configured. While `HugePageArray` tries an aligned allocation, it suspends the handler, so a failed attempt can still fall back to ordinary memory. Cost: responses still in the output buffer (up to 64 KiB) are lost, and the book's state at that point is not defined |
| Price type | Fixed-point `int64_t`, 4 decimals | `double` | Exact comparison and printing. Cost: more than 4 decimals is rejected rather than rounded |
| Polymorphism | Templates and concepts | Virtual interfaces | Inlined calls in the hot loop; one engine tested against every book; containers swappable for reference implementations |
| Input | `read(2)` in 64 KiB blocks, lines as views into the block | `std::getline` into a `std::string`; `mmap` | No copy or stream extraction per line, and a line can never make the reader allocate (an overlong one is skipped). `mmap` only works for regular files, so pipes and terminals would still need `read(2)`. Cost: the reader handles lines split across reads itself |
| Output | Own 64 KiB buffer and `write(2)`, flushed before every read that may wait on a terminal or pipe | `std::cout` per line | One system call per 64 KiB on file input, and an immediate response on interactive input |
| Threads | One | Separate parse / match / output threads | Matching is sequential (price-time priority), and at tens of nanoseconds per message passing messages between threads would cost more than it saves. A production system would still run network I/O and parsing on other threads (see below); matching stays on one thread |

---

## Production-level enhancements

None of the following is implemented. Each row states what the submitted program does today and what a production version would change.

| Area | Today | Production change | Why |
|---|---|---|---|
| Huge pages | Requested with `madvise`; the kernel may refuse, and then ordinary pages are used | `MAP_HUGETLB` from a pool reserved by the administrator, and `mlock` | Huge pages and memory residency become guaranteed instead of best-effort |
| Startup | The kernel zeroes the 96 MiB, then the constructors write them again (empty ladder slots, the pool's free list) | Map the arrays with `mmap`, let a zeroed slot mean "empty" (store `level + 1` in ladder slots, hand out pool slots from a high-water mark), prefault with `MADV_POPULATE_WRITE` | The memory is written once, so startup is shorter |
| Capacity | Fixed at 1,048,576 resting orders; the level pool has the same size | Configurable capacity, a smaller level pool, pool usage exposed for monitoring | Memory sized to the instrument, and an alert before the book fills |
| Order node | 32 bytes, with the order id next to the fields matching uses | Keep quantity and links together and store the id elsewhere | More nodes per cache line when a sweep walks a queue |
| Ladder slot unit | One slot per 0.0001; a 0.01-tick instrument uses 1 slot in 100 | One slot per real tick of the instrument | 100× denser, so neighbouring levels share cache lines |
| Ladder window | Fixed around the first price; prices outside go to a `std::map` | Re-centre the window when the market drifts | Keeps every active price on the constant-time path |
| Parsing | Fields found with `find` and converted with `std::from_chars` | SIMD field splitting and a specialised integer parser | Fewer instructions and branches per message |
| Message format | Text lines on stdin and stdout | Binary fixed-size messages, received from the network with kernel bypass | No text parsing or formatting, and no kernel on the receive path |
| CPU | One process; the benchmark script pins it with `taskset` | An isolated core (`isolcpus`, `nohz_full`, interrupts elsewhere), no frequency scaling or deep C-states | Fewer interruptions and stable latency |
| Threads | One thread reads, matches and writes | Network and parsing thread → lock-free single-producer single-consumer ring → matching thread → ring → publishing thread | The matching thread never blocks or makes a system call |
| Instruments | One book | One book and one matching thread per instrument or group | Books are independent, so this scales without locks |
| Recovery | The book exists only in memory | A journal of inbound messages and periodic snapshots | The book can be rebuilt after a restart; replaying a journal also gives regression tests |
| Latency measurement | `bench_latency` times `process()` alone, with warm caches | Timestamps at receive, parsed, matched and sent, written to a preallocated ring (e.g. a timer policy parameter of `MatchingEngine` that compiles to nothing by default) | Measures the real path in production |
| Large-scale check | The Python model checks trade and error counts | The model emits the exact expected output, compared on many seeds | The check also covers prices, ids and the order of the output |
| Build | `-O3 -march=native` | Profile-guided and link-time optimisation | Better inlining and code layout from real workloads |

---

## Project layout and history

| Path | Contents |
|---|---|
| `include/common/` | `types.hpp` (types, fixed-point prices, limits), `book_types.hpp` (`Order`, `RestingFillResult`, `RestResult`, `OrderBookLike`), `line_reader.hpp`, `input_parser.hpp`, `output_sink.hpp` |
| `include/engine/` | `matching_engine.hpp` (`MatchingEngine<Book, Sink>`), `run.hpp` (`run_engine<Book>()`, `configure_process()`, `is_stream()`, the out-of-memory handler) |
| `include/baseline/` | Baseline book: `order_book.hpp`, `price_level.hpp` |
| `include/optimised_book/` | Optimised book: `optimised_order_book.hpp`, `intrusive_price_level.hpp`, `order_node.hpp`, `container_concepts.hpp` (`OrderIndexMap`, `PriceLadder`) |
| `include/containers/` | `flat_hash_map.hpp` (order index), `tick_ladder.hpp` (price ladder), and their standard-library counterparts `std_hash_map.hpp`, `std_map_ladder.hpp` |
| `include/memory/` | `slab_pool.hpp` (fixed-capacity, index-based object pool), `huge_page_array.hpp` (fixed-size array that requests transparent huge pages) |
| `CMakeLists.txt`, `tests/CMakeLists.txt` | The executables, the `ME_HUGE_PAGES` and `ME_SANITIZE` options, and the tests |
| `src/main.cpp` | The application |
| `bench/` | `main_baseline.cpp` (baseline build), `bench_latency.cpp` (per-message latency) |
| `scripts/` | `generate_benchmark.py` (datasets), `run_benchmarks.sh` (verification, timing, latency, report), `format.sh` (clang-format over the sources) |
| `tests/unit/` | The doctest suite (see [Unit tests](#1-unit-tests-testsunit)) and `test_support.hpp` (shared helpers) |
| `tests/data/` | 8 datasets: `.in` input, `.out` expected stdout, `.err` expected stderr |
| `tests/check_datasets.sh`, `tests/check_datasets_selftest.sh` | The dataset checker and its self-test |
| `tests/check_fatal_errors.sh`, `tests/fatal_alloc_probe.cpp` | Out of memory at startup (under an address-space limit) and while running (an impossible allocation): `Error: fatal: out of memory`, exit status 2 |
| `tests/doctest.h` | Test framework (single header) |
| `bench_results/report.md` | The benchmark report the [Results](#results) come from |

The project was built in this order:

1. A working baseline with separate components (parser, engine, book, sink), unit tests and standard containers.
2. Profiling under load, which pointed at the cancel path (linear scan of a level), allocation per order and level, and pointer chasing between index, tree and deque.
3. The optimised book behind the same interface (intrusive FIFO levels, a direct id → node index, slab pools), with the engine made a template over the book.
4. Verification and measurement: tests on every book, hand-written datasets, the identical-output check on 1M-message datasets, timing with `perf` counters, and per-message latency.
5. The open-addressing order index and the tick-indexed price ladder, each measured against the standard container it replaced and tested against it with randomised operations.
6. Transparent huge pages, measured A/B against the same program without the request.
7. Block-wise input reading, verified byte for byte against the previous version.
8. Robustness: separate error reasons when an order's remainder cannot rest, the `OrderBookLike` concept, the sanitizer build option, flushing before every read that may wait, exit-status checks in the dataset and benchmark scripts, and fail-fast handling of out of memory.

A possible next step is an identical-output comparison with the baseline on generated data inside `ctest`; today only the benchmark script compares the books at scale.
