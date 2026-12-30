# Performance Investigation & Measurements

Measured on `11th Gen Intel(R) Core(TM) i5-1135G7 @ 2.40GHz` (4 vCPUs, 2 cores / 2 threads per core), `Linux 6.18.33.2-microsoft-standard-WSL2 #1 SMP PREEMPT_DYNAMIC x86_64`, `g++ (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0`, `CMAKE_BUILD_TYPE=Release` (`-O3 -DNDEBUG -Wall -Wextra`; C++17 for gateway/feed/benchmarks, C++14 for `sim_exchange`).

All loopback order round-trip numbers include QuickFIX, its `FileStore`/`FileLog` disk writes, and the Linux kernel TCP loopback stack. They are not low-latency trading performance.

## Microbenchmarks (in-memory)

```bash
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --target sim_exchange gateway bench_fix bench_feed -j
./build-release/bench_fix && ./build-release/bench_feed
```

| Benchmark | Workload | Latest run | Earlier run |
| --- | --- | --- | --- |
| `bench_fix` | 600,000 FIX 4.4 msgs (100,000 × fixed 6-msg mix) | `697.0 ns/msg` (`1,434,730 msgs/sec`, `0.418 s`) | `1109.3 ns/msg` (`901,453 msgs/sec`, `0.666 s`) |
| `bench_feed` | 1,000,000 ITCH 5.0 msgs (5 symbols, `A`/`E`/`X`/`D` bounded live book) | `38.2 ns/msg` (`26,147,700 msgs/sec`, `0.038 s`) | `62.4 ns/msg` (`16,027,200 msgs/sec`, `0.062 s`) |

## Loopback RTT: diagnosing and fixing the `status.json` tail

### Before: synchronous `status.json` rewrite on every order and report

Initially, `gateway/main.cpp` called `write_status()` (serializing *all* `N` orders via temp-file write + rename) on every `NEW`, every `CANCEL`, and every inbound `ExecReport` (`3×` per order, $O(N^2)$ total writes).

```text
n=100   (warmup=50):  total_elapsed_s=1.527  ack p50=1410.9 us  p99= 74451.7 us  max= 79239.1 us  fill p50=2684.6 us  p99= 81048.8 us  max=295515.2 us
n=200   (warmup=50):  total_elapsed_s=3.886  ack p50=1125.1 us  p99=135832.5 us  max=204887.5 us  fill p50=2201.1 us  p99=139414.5 us  max=292113.9 us
n=300   (warmup=50):  total_elapsed_s=2.077  ack p50=1066.6 us  p99= 70194.6 us  max= 72725.6 us  fill p50=2077.6 us  p99= 73952.6 us  max=140144.1 us
n=600   (warmup=50):  total_elapsed_s=6.403  ack p50=1787.9 us  p99= 53309.7 us  max=112630.6 us  fill p50=3632.0 us  p99= 57356.1 us  max=115549.0 us
n=10000 (warmup=200): timed out (> 180 s, cancelled)
```

A separate leg-by-leg trace on `n=200` (50 warm-up orders, `/tmp` ext4) measured:

- Overall ack: `p50=575.4 µs`, `p90=861.3 µs`, `p95=1161.8 µs`, `p99=10350.3 µs`, `max=45918.3 µs` (`2` > 5 ms, `1` > 20 ms, `1` > 40 ms).
- `gw_D -> ex_D`: `p50=75.0 µs`, `p99=283.3 µs`. Both sides enable `TCP_NODELAY` (`gateway/main.cpp:774` and `SocketNodelay=Y` in `sim/acceptor.cfg.template:4`), ruling out Nagle/delayed ACK on the FIX socket.
- `ex_D -> ex_N`: `p50=94.0 µs`, `p99=227.0 µs`. QuickFIX `FileStore`/`FileLog` was not the tail spike in this run.
- `ex_N -> gw_N`: `p50=402.4 µs`, `p99=10177.2 µs`, `max=45679.9 µs`.
- Standalone ext4 atomic `status.json` write/rename (`28,103 B`, 200 orders): `p50=303.6 µs`, `p95=518.3 µs`, `p99=3385.8 µs`, `max=4811.9 µs`.
- Control socket `NEW` handler RTT (includes `write_status()` after flushing `35=D`): `p50=829.6 µs`, `p95=2806.9 µs`, `p99=4435.6 µs`, `max=10887.9 µs`.

Note that the standalone write `p99` (`3.39 ms`) and `NEW` handler `p99` (`4.44 ms`) were smaller than the `10.18 ms` (and earlier `53–81 ms`) tails, showing run-to-run variance on WSL2 ext4/scheduling on top of the synchronous writes.

### Change

Removed the three per-order/per-report `write_status()` calls in `gateway/main.cpp` (`handle_tcp_read`, `NEW`, and `CANCEL`). `status.json` is now written every 1 s by the main `poll()` loop, on session state transitions, and on startup/shutdown (matching §7.3 of `docs/SPEC.md`).

### After: `status.json` throttled to 1 Hz + session state change

```bash
python3 bench/bench_rtt.py --build-dir build-release --warmup 50 --orders 200
python3 bench/bench_rtt.py --build-dir build-release --warmup 200 --orders 10000
```

| Orders (`n`) | Warm-up | `total_elapsed_s` | `ack p50` | `ack p99` | `ack max` | `fill p50` | `fill p99` | `fill max` |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 200 (before) | 50 | `3.886 s` | `1125.1 µs` | `135832.5 µs` | `204887.5 µs` | `2201.1 µs` | `139414.5 µs` | `292113.9 µs` |
| **200 (after)** | **50** | **`0.080 s`** | **`103.3 µs`** | **`241.0 µs`** | **`291.4 µs`** | **`154.8 µs`** | **`260.3 µs`** | **`308.1 µs`** |
| 10,000 (before) | 200 | `> 180 s` (timeout) | — | — | — | — | — | — |
| **10,000 (after)** | **200** | **`3.559 s`** | **`124.7 µs`** | **`401.3 µs`** | **`19243.2 µs`** | **`170.1 µs`** | **`491.8 µs`** | **`19257.8 µs`** |

Removing the per-message `status.json` rewrites cut `n=200` elapsed time from `3.89 s` to `0.080 s` (`48×`), cut `ack p50` from `1.13 ms` to `103 µs` (`11×`) and `ack p99` from `135.8 ms` to `241 µs` (`563×`), and allowed the 10,000-order run to complete in `3.56 s`. The remaining `19.2 ms` max spike on `n=10000` was not separately traced; the periodic 1 Hz `status.json` serialization of thousands of orders is a likely suspect.
