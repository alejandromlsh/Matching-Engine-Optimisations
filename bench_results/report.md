# Benchmark report

- Date: 2026-10-07T14:54Z
- Commit: v1.0.0-15-gb3cbf80-dirty
- CPU: AMD Ryzen AI 9 HX 370 w/ Radeon 890M
- Pinned to: CPU 1, max 5158 MHz
- Compiler: c++ (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0
- Kernel: 7.0.0-110030-tuxedo; THP enabled: always [madvise] never; THP defrag: always defer defer+madvise [madvise] never
- Huge-page backing after startup (AnonHugePages): optimised 98304 kB, optimised_nothp 0 kB, baseline 0 kB
- Events per dataset: 1000000, seed 1; median, min and max of 7 runs after 1 warm-up
- Wall time is end to end: process start + parse + match + output (written to /dev/null).
- Startup (empty input): optimised 10.443 ms, optimised_nothp 22.863 ms, baseline 1.674 ms.
  'net ns/msg' subtracts the startup time of the same executable.
- perf counters: median of 7 separate runs, whole process (user + kernel, startup included).
  GHz = cycles / task-clock, the average core clock while the process was running.

| Profile | Book | Median ms | Min-max ms | ns/msg | net ns/msg | GHz | cycles/msg | instr/msg | IPC | branch-miss/msg | L1d-miss/msg | dTLB-miss/msg | page faults |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| realistic | optimised | 53.816 | 48.530-68.689 | 54 | 43 | 4.90 | 208.3 | 750.6 | 3.60 | 1.6 | 5.9 | 0.0 | 297 |
| realistic | optimised_nothp | 61.752 | 59.164-62.238 | 62 | 39 | 5.01 | 290.8 | 891.2 | 3.06 | 1.6 | 6.5 | 0.1 | 24819 |
| realistic | baseline | 83.912 | 83.317-88.488 | 84 | 82 | 4.97 | 402.3 | 1055.0 | 2.62 | 5.5 | 15.2 | 0.0 | 244 |
| deep | optimised | 40.980 | 36.431-44.892 | 41 | 31 | 4.99 | 169.1 | 657.8 | 3.89 | 1.0 | 6.0 | 0.0 | 297 |
| deep | optimised_nothp | 51.973 | 50.426-55.355 | 52 | 29 | 4.87 | 278.5 | 797.5 | 2.86 | 1.1 | 6.6 | 0.1 | 24819 |
| deep | baseline | 832.939 | 796.928-851.360 | 833 | 831 | 4.97 | 4017.9 | 12103.3 | 3.01 | 5.4 | 782.4 | 0.0 | 944 |
| wide | optimised | 48.926 | 48.345-51.635 | 49 | 38 | 5.01 | 247.5 | 754.0 | 3.05 | 1.6 | 7.8 | 0.0 | 297 |
| wide | optimised_nothp | 72.705 | 67.547-97.575 | 73 | 50 | 5.01 | 343.5 | 893.9 | 2.60 | 1.7 | 8.4 | 0.1 | 24820 |
| wide | baseline | 236.720 | 223.132-300.940 | 237 | 235 | 5.04 | 1166.4 | 1141.4 | 0.98 | 10.2 | 26.2 | 0.9 | 7185 |

## Per-message latency

Time of each MatchingEngine::process() call (book + matching only: input is
parsed beforehand, output goes to a counting sink), measured with the TSC.

### realistic_1000000_s1.txt

1000000 messages; TSC 1.996 GHz (calibrated), timer overhead 20 ticks subtracted.

#### Optimised book (tick ladder)

| Operation | Count | p50 ns | p90 ns | p99 ns | p99.9 ns | p99.99 ns | max ns |
|---|---|---|---|---|---|---|---|
| Add, no match (rests) | 497981 | 20 | 30 | 30 | 160 | 361 | 33593 |
| Add, matches | 102113 | 30 | 50 | 70 | 160 | 441 | 14547 |
| Cancel | 399906 | 20 | 30 | 30 | 130 | 291 | 34946 |
| Add, matches: per trade | 102113 | 20 | 30 | 60 | 100 | 301 | 14547 |
| All messages | 1000000 | 20 | 30 | 50 | 150 | 351 | 34946 |

#### Optimised book with std::map ladder

| Operation | Count | p50 ns | p90 ns | p99 ns | p99.9 ns | p99.99 ns | max ns |
|---|---|---|---|---|---|---|---|
| Add, no match (rests) | 497981 | 30 | 40 | 60 | 130 | 341 | 156535 |
| Add, matches | 102113 | 30 | 60 | 90 | 140 | 521 | 172525 |
| Cancel | 399906 | 20 | 30 | 30 | 130 | 341 | 148911 |
| Add, matches: per trade | 102113 | 20 | 30 | 70 | 110 | 461 | 86263 |
| All messages | 1000000 | 30 | 40 | 60 | 130 | 351 | 172525 |

#### Baseline book

| Operation | Count | p50 ns | p90 ns | p99 ns | p99.9 ns | p99.99 ns | max ns |
|---|---|---|---|---|---|---|---|
| Add, no match (rests) | 497981 | 40 | 60 | 90 | 160 | 1563 | 226948 |
| Add, matches | 102113 | 40 | 90 | 140 | 210 | 1733 | 228451 |
| Cancel | 399906 | 90 | 120 | 140 | 180 | 1924 | 165572 |
| Add, matches: per trade | 102113 | 25 | 40 | 100 | 150 | 1683 | 166785 |
| All messages | 1000000 | 50 | 110 | 130 | 180 | 1853 | 228451 |

### deep_1000000_s1.txt

1000000 messages; TSC 1.996 GHz (calibrated), timer overhead 20 ticks subtracted.

#### Optimised book (tick ladder)

| Operation | Count | p50 ns | p90 ns | p99 ns | p99.9 ns | p99.99 ns | max ns |
|---|---|---|---|---|---|---|---|
| Add, no match (rests) | 513915 | 20 | 30 | 40 | 240 | 381 | 21320 |
| Add, matches | 35795 | 40 | 60 | 80 | 230 | 361 | 2194 |
| Cancel | 450290 | 20 | 30 | 40 | 250 | 391 | 30217 |
| Add, matches: per trade | 35795 | 20 | 40 | 60 | 110 | 271 | 1097 |
| All messages | 1000000 | 20 | 30 | 60 | 250 | 381 | 30217 |

#### Optimised book with std::map ladder

| Operation | Count | p50 ns | p90 ns | p99 ns | p99.9 ns | p99.99 ns | max ns |
|---|---|---|---|---|---|---|---|
| Add, no match (rests) | 513915 | 20 | 30 | 40 | 250 | 401 | 25037 |
| Add, matches | 35795 | 30 | 60 | 90 | 230 | 631 | 2795 |
| Cancel | 450290 | 20 | 30 | 40 | 230 | 451 | 26470 |
| Add, matches: per trade | 35795 | 20 | 40 | 70 | 130 | 331 | 1398 |
| All messages | 1000000 | 20 | 30 | 60 | 240 | 431 | 26470 |

#### Baseline book

| Operation | Count | p50 ns | p90 ns | p99 ns | p99.9 ns | p99.99 ns | max ns |
|---|---|---|---|---|---|---|---|
| Add, no match (rests) | 513915 | 40 | 70 | 220 | 351 | 1162 | 164120 |
| Add, matches | 35795 | 70 | 150 | 281 | 471 | 832 | 2865 |
| Cancel | 450290 | 1413 | 3957 | 5420 | 9598 | 222810 | 239071 |
| Add, matches: per trade | 35795 | 40 | 90 | 190 | 331 | 541 | 2865 |
| All messages | 1000000 | 80 | 2976 | 5040 | 6873 | 153720 | 239071 |

### wide_1000000_s1.txt

1000000 messages; TSC 1.996 GHz (calibrated), timer overhead 20 ticks subtracted.

#### Optimised book (tick ladder)

| Operation | Count | p50 ns | p90 ns | p99 ns | p99.9 ns | p99.99 ns | max ns |
|---|---|---|---|---|---|---|---|
| Add, no match (rests) | 594209 | 30 | 30 | 120 | 250 | 411 | 20398 |
| Add, matches | 55573 | 40 | 60 | 130 | 250 | 511 | 2485 |
| Cancel | 350218 | 40 | 120 | 240 | 391 | 741 | 33523 |
| Add, matches: per trade | 55573 | 20 | 40 | 60 | 105 | 381 | 1242 |
| All messages | 1000000 | 30 | 40 | 190 | 321 | 561 | 33523 |

#### Optimised book with std::map ladder

| Operation | Count | p50 ns | p90 ns | p99 ns | p99.9 ns | p99.99 ns | max ns |
|---|---|---|---|---|---|---|---|
| Add, no match (rests) | 594209 | 90 | 110 | 180 | 351 | 2845 | 195869 |
| Add, matches | 55573 | 40 | 90 | 150 | 271 | 441 | 229773 |
| Cancel | 350218 | 40 | 130 | 260 | 431 | 2915 | 132079 |
| Add, matches: per trade | 55573 | 25 | 40 | 90 | 135 | 351 | 57443 |
| All messages | 1000000 | 80 | 120 | 210 | 381 | 2765 | 229773 |

#### Baseline book

| Operation | Count | p50 ns | p90 ns | p99 ns | p99.9 ns | p99.99 ns | max ns |
|---|---|---|---|---|---|---|---|
| Add, no match (rests) | 594209 | 110 | 150 | 281 | 461 | 2525 | 6743388 |
| Add, matches | 55573 | 70 | 180 | 381 | 631 | 1713 | 4809 |
| Cancel | 350218 | 190 | 411 | 611 | 892 | 3406 | 225495 |
| Add, matches: per trade | 55573 | 37 | 97 | 200 | 341 | 574 | 2405 |
| All messages | 1000000 | 130 | 291 | 531 | 731 | 2815 | 6743388 |
