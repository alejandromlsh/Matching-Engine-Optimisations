#!/usr/bin/env python3
"""
Benchmark dataset generator for the matching engine.

It runs a small price-time order book while generating, so it knows exactly
which orders are still resting. That keeps the message mix under control:
"valid" cancels always hit a resting order, and every unknown cancel or bad
line is deliberate (each one makes the engine write an error to stderr).

Profiles (pick with --profile):
  realistic   tick-aligned prices around a drifting mid, cancel-heavy flow
  deep        very few price levels with long FIFO queues (stresses cancel
              in the middle of a level: O(N) deque vs O(1) intrusive list)
  wide        prices spread over thousands of levels (stresses the price
              ladder: std::map vs tick-indexed array)
  robustness  realistic flow plus malformed lines, duplicate ids and unknown
              cancels; for correctness checks, NOT for timing

Usage:
  generate_benchmark.py --profile realistic -n 1000000 --seed 1 -o bench_data/realistic.txt
"""

import argparse
import heapq
import random
import sys
from collections import deque
from dataclasses import dataclass


@dataclass(frozen=True)
class Profile:
    tick: int                # price step in 1/10000 units (100 = 0.01)
    passive_ticks: int       # passive orders rest 1..passive_ticks ticks from mid
    aggressive_ticks: int    # aggressive orders cross up to this many ticks
    p_cancel: float          # share of messages that cancel a resting order
    p_aggressive: float      # share of messages that cross the spread
    p_unknown_cancel: float  # share of messages that cancel an id that is not resting
    p_bad_line: float        # share of malformed lines
    p_duplicate_id: float    # share of adds that reuse a resting id
    drift: float             # probability per message that the mid moves one tick
    max_qty: int


PROFILES = {
    "realistic":  Profile(100,   20,  5, 0.40, 0.10, 0.000, 0.000, 0.000, 0.02, 200),
    "deep":       Profile(100,    2,  1, 0.45, 0.05, 0.000, 0.000, 0.000, 0.00, 100),
    "wide":       Profile(1,   5000, 50, 0.35, 0.10, 0.000, 0.000, 0.000, 0.02, 200),
    "robustness": Profile(100,   20,  5, 0.35, 0.10, 0.020, 0.010, 0.005, 0.02, 200),
}


def fmt_price(p: int) -> str:
    """Fixed-point (1/10000) to the engine's decimal text format."""
    sign = "-" if p < 0 else ""
    p = abs(p)
    whole, frac = divmod(p, 10000)
    if frac == 0:
        return f"{sign}{whole}"
    return f"{sign}{whole}.{frac:04d}".rstrip("0")


class Book:
    """Minimal price-time book, used only to know which ids are resting."""

    def __init__(self):
        self.levels = ({}, {})  # side -> {price: deque[id]}
        self.heaps = ([], [])   # bids: max-heap via -price, asks: min-heap
        self.orders = {}        # id -> [side, price, qty]
        self.live = []          # resting ids, for O(1) random choice
        self.pos = {}           # id -> index in self.live
        self.trades = 0

    def _best(self, side):
        heap, levels = self.heaps[side], self.levels[side]
        while heap:
            price = -heap[0] if side == 0 else heap[0]
            if price in levels:
                return price
            heapq.heappop(heap)  # lazily drop emptied levels
        return None

    def _live_remove(self, oid):
        i = self.pos.pop(oid)
        last = self.live.pop()
        if last != oid:
            self.live[i] = last
            self.pos[last] = i

    def _drop(self, oid):
        side, price, _ = self.orders.pop(oid)
        q = self.levels[side][price]
        if q[0] == oid:
            q.popleft()
        else:
            q.remove(oid)
        if not q:
            del self.levels[side][price]
        self._live_remove(oid)

    def add(self, oid, side, qty, price):
        opp = 1 - side
        while qty > 0:
            best = self._best(opp)
            if best is None or (price < best if side == 0 else price > best):
                break
            rid = self.levels[opp][best][0]
            traded = min(qty, self.orders[rid][2])
            qty -= traded
            self.orders[rid][2] -= traded
            self.trades += 1
            if self.orders[rid][2] == 0:
                self._drop(rid)
        if qty > 0:
            levels = self.levels[side]
            if price not in levels:
                levels[price] = deque()
                heapq.heappush(self.heaps[side], -price if side == 0 else price)
            levels[price].append(oid)
            self.orders[oid] = [side, price, qty]
            self.pos[oid] = len(self.live)
            self.live.append(oid)

    def cancel(self, oid):
        self._drop(oid)


BAD_LINES = ["garbage_token", "99,101,0,10,100.0", "0,,0,10,100.0", "0,100,2,10,100.0",
             "0,100,0,0,100.0", "0,100,0,10,abc", "1,", "0,100,0,10,100.0,"]


def generate(profile: Profile, n: int, seed: int, out):
    rnd = random.Random(seed)
    book = Book()
    mid = 1_000_000  # 100.0000
    next_id = 1
    stats = dict(adds=0, aggressive=0, cancels=0, unknown_cancels=0, bad_lines=0, duplicate_ids=0)
    write = out.write

    for _ in range(n):
        if profile.drift and rnd.random() < profile.drift:
            mid += profile.tick if rnd.random() < 0.5 else -profile.tick

        r = rnd.random()
        if r < profile.p_bad_line:
            write(rnd.choice(BAD_LINES) + "\n")
            stats["bad_lines"] += 1
            continue
        r -= profile.p_bad_line

        if r < profile.p_unknown_cancel:
            write(f"1,{next_id + 10_000_000}\n")
            stats["unknown_cancels"] += 1
            continue
        r -= profile.p_unknown_cancel

        if r < profile.p_cancel and book.live:
            oid = book.live[rnd.randrange(len(book.live))]
            book.cancel(oid)
            write(f"1,{oid}\n")
            stats["cancels"] += 1
            continue
        r -= profile.p_cancel

        side = rnd.randint(0, 1)
        qty = rnd.randint(1, profile.max_qty)
        if r < profile.p_aggressive:
            ticks = rnd.randint(0, profile.aggressive_ticks)
            price = mid + ticks * profile.tick if side == 0 else mid - ticks * profile.tick
            stats["aggressive"] += 1
        else:
            ticks = rnd.randint(1, profile.passive_ticks)
            price = mid - ticks * profile.tick if side == 0 else mid + ticks * profile.tick

        if profile.p_duplicate_id and book.live and rnd.random() < profile.p_duplicate_id:
            write(f"0,{book.live[rnd.randrange(len(book.live))]},{side},{qty},{fmt_price(price)}\n")
            stats["duplicate_ids"] += 1  # the engine rejects it; book unchanged
            continue

        oid = next_id
        next_id += 1
        book.add(oid, side, qty, price)
        write(f"0,{oid},{side},{qty},{fmt_price(price)}\n")
        stats["adds"] += 1

    stats["expected_trades"] = book.trades
    stats["resting_at_end"] = len(book.orders)
    stats["levels_at_end"] = len(book.levels[0]) + len(book.levels[1])
    stats["expected_stderr_lines"] = stats["unknown_cancels"] + stats["bad_lines"] + stats["duplicate_ids"]
    return stats


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--profile", choices=PROFILES, default="realistic")
    ap.add_argument("-n", "--events", type=int, default=1_000_000)
    ap.add_argument("--seed", type=int, default=1)  # same default as run_benchmarks.sh
    ap.add_argument("-o", "--output", required=True)
    args = ap.parse_args()

    with open(args.output, "w", buffering=1 << 20) as out:
        stats = generate(PROFILES[args.profile], args.events, args.seed, out)

    print(f"{args.output}: profile={args.profile} events={args.events:,} seed={args.seed}", file=sys.stderr)
    for k, v in stats.items():
        print(f"  {k:22} {v:,}", file=sys.stderr)


if __name__ == "__main__":
    main()

