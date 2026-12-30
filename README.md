# Trading Connectivity Kit

When a FIX trading session or market data feed drops a message, stalls, or loses its journal, support engineers have to answer three questions fast: **what was lost, was it recovered, and why**. This kit pairs a C++17 FIX 4.4 gateway, a QuickFIX 1.15.1 exchange simulator, a TCP fault-injection proxy, a C++17 MoldUDP64/ITCH 5.0 market data adaptor with Python replay/fault tools, a read-only HTML status page, and an independent Python `doctor` tool that reads **only** the runtime logs to diagnose each failure.

Stage 1 (`M0–M6`, FIX side + `doctor` + `F00–F08`) and Stage 2 (`M7–M10`, market data adaptor + `F09–F11` + status page + benchmarks) are implemented.

## Architecture

```text
 gwctl --unix socket--> GATEWAY (C++17) <--TCP--> faultproxy (Py) <--TCP--> sim_exchange (QuickFIX, C++14)
                           | wire.log, events.jsonl, journal.bin, status.json

 replay.py --MoldUDP64/UDP--> ADAPTOR (C++17)
      ^------ re-request -------|  events.jsonl, status.json, book.csv, snapshots.csv

 doctor.py reads gw/ and feed/ logs (and optional --peer-log); never reads faultproxy.jsonl, replay.jsonl, or scenarios/.
 status.py serves a read-only, auto-refreshing HTML view on 127.0.0.1 from status.json, book.csv, and doctor findings.
```

## One-command install & verify

```bash
./install.sh
```

`install.sh` installs the approved Ubuntu 24.04 packages (`build-essential`, `cmake`, `libquickfix-dev`, `libgtest-dev`, `python3`, `clang`, `libclang-rt-18-dev`, `ca-certificates`, `git`), configures and builds with CMake, runs `ctest`, and runs `python3 scenarios/run.py`.

## Scorecard (measured)

Full details and unedited evidence live in [docs/scorecard.md](docs/scorecard.md).

| Scenario | Fault | Pass rate (`--repeat 20`) | Exit |
| --- | --- | --- | --- |
| F00 | Clean run (FIX fill/rest/cancel + feed replay) | **20/20** | 0 |
| F01 | Dropped execution report (`EXCH->GW`) | **20/20** | 1 |
| F02 | Dropped new order (`GW->EXCH`) | **20/20** | 1 |
| F03 | Dropped order goes stale (`stale_after_s=2`) | **20/20**\* | 2 |
| F04 | Corrupted checksum (`EXCH->GW`) | **20/20** | 1 |
| F05 | Lost `journal.bin` after `SIGKILL` | **0/20**\*\* | — |
| F06 | Blackholed exchange (`heartbtint=2`) | **20/20** | 1 |
| F07 | Delayed execution report (`delay_ms=500`) | **20/20** | 1 |
| F08 | Rejected order (symbol `BAD`) | **20/20** | 1 |
| F09 | Feed loss (drop packets 4 & 5) | **20/20** | 1 |
| F10 | Unrecoverable feed loss (`--no-rerequest`) | **20/20** | 2 |
| F11 | Feed duplicate (pkt 3) & reorder (swap pkt 6) | **20/20** | 0 |

\*Pre-fix `F03` scored `17/20` in M6 due to WSL2 `CLOCK_REALTIME` jumping backward `~2.0 s` during `sleep_s 3`; fixed in `gateway/main.cpp` using monotonic elapsed time for in-process entries.  
\*\*`F05` hit `name 'signal' is not defined` because `scenarios/run.py:77` calls `signal.SIGKILL` without `import signal` (introduced when `scenarios/run.py` was updated in M9; `F05` scored `20/20` in M6).

## Benchmarks (measured, `Release`: `-O3 -DNDEBUG`, `g++ 13.3.0`)

Measured on `11th Gen Intel(R) Core(TM) i5-1135G7 @ 2.40GHz`, `Linux 6.18.33.2-microsoft-standard-WSL2 x86_64`.

- **FIX parse (`bench_fix`):** `1109.32 ns/msg` (`901,453 msgs/sec`) over 600,000 messages (fixed 6-message mix).
- **Feed decode + book update (`bench_feed`):** `62.39 ns/msg` (`16,027,200 msgs/sec`) over 1,000,000 in-memory ITCH 5.0 messages across 5 symbols.
- **Order-to-report loopback RTT (`bench/bench_rtt.py`):** Includes QuickFIX, `FileStore`/`FileLog` disk writes, and the kernel TCP loopback stack — this is **not** low-latency trading performance. A single-session 10,000-order run timed out (>180 s) because `gateway/main.cpp` rewrites the full `status.json` (all $N$ orders) 3× per order ($O(N^2)$). Short scaling runs (`n=100/300/600`, 50 warm-up) measured `ack_p50` `1.07–1.79 ms` and `fill_p50` `2.08–3.63 ms`. See [docs/scorecard.md](docs/scorecard.md).

## Fuzzing & unrun checks

- **`fuzz_fix` (`clang 18.1.3`, ASan + UBSan):** `996,467` runs in `61 s`, exit `0`, zero crashes.
- **`fuzz_mold` (`clang 18.1.3`, ASan + UBSan):** `146,864` runs in `11 s`, exit `0`, zero crashes.
- **Docker fresh-container check:** **not run** (`docker` is not installed).
- **Real Nasdaq ITCH day-file slice:** **not run** (no network access in sandbox).
- **Held-out combinations (§11):** **pending**.

## Design choices

- **Single process, single thread (`poll()`):** No locks, queues, databases, or message buses.
- **Pure state machines:** `Session`, `OrderStore`, `plan_resend()`, and `Recovery` never touch sockets or system clocks, so every protocol, order, and feed recovery edge case is a deterministic unit or property test.
- **Fixed-point prices & minimal JSON:** Prices stay as integer/string decimals (4 decimal places, no float); C++ writes JSON using a tiny escaping helper and never parses JSON.
- **Append-only binary journal (`J1`):** Uses `O_APPEND` and `write(2)` with IEEE CRC-32; outbound messages are journaled **before** `send()`, inbound messages are applied **then** journaled; tail truncation repairs incomplete final writes while mid-file corruption refuses to start (exit `3`).
- **QuickFIX isolation:** Ubuntu 24.04's `libquickfix-dev 1.15.1` uses C++98 dynamic exception specifications removed in C++17, so only `sim_exchange` compiles with C++14 while gateway and feed compile with C++17.
- **Merged GapFills:** Consecutive gap-filled sequence numbers are emitted as a single `SequenceReset-GapFill` (`123=Y`) because probe P8 verified QuickFIX can execute queued orders behind split gap fills.
- **Independent diagnostics & read-only status page:** `doctor.py` and `status.py` use Python's standard library only. `doctor.py` never reads `faultproxy.jsonl`, `replay.jsonl`, scenario files, or expected answers. `status.py` binds to `127.0.0.1` only, escapes all dynamic HTML values, includes no `<button>` or `<form>`, and auto-refreshes every 2 s.

## Deliberate limits and out of scope

- **No TLS (FIXS):** The FIX standard requires TLS over TCP; this kit runs on `127.0.0.1` plaintext for local testing.
- **No `fsync` / power-loss durability:** `journal.bin` uses `O_APPEND` + `write(2)` so it survives process crashes (`SIGKILL`), not OS crashes or power loss.
- **No cancel before acknowledgement:** Cancelling an unacknowledged (`PENDING_NEW`) order is refused (`not_cancellable`).
- **A lost replay cannot be seen by the sender:** Probe P9 confirmed QuickFIX does not repeat an unanswered `ResendRequest`; if the gateway's own replay is dropped, the exchange stays stuck and `doctor` surfaces it as `ORDER_UNANSWERED`.
- **Clocks must match to compare two sides:** `--peer-log` latency and transit-delay attribution compare timestamps across logs (on one machine they share a clock; in production, clocks must be synchronized).
- **Also out of scope:** real matching engine, order replace, multiple sessions, daily session schedules, lock-free queues, kernel bypass, feed snapshots, multicast, Java, and Scala.

## Running checks & status page

```bash
ctest --test-dir build --output-on-failure
cmake -S . -B build-asan -DKIT_SANITIZE=ON && cmake --build build-asan -j && ctest --test-dir build-asan -R "unit_" --output-on-failure
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release && cmake --build build-release --target sim_exchange gateway bench_fix bench_feed -j
./build-release/bench_fix && ./build-release/bench_feed
python3 tools/status.py --run-dir <a kept run> --port 8000
python3 scenarios/run.py --repeat 20
```

## Notes

Per-milestone notes live under [docs/notes/](docs/notes/) (`M0.md` through `M10.md`). Specification: [docs/SPEC.md](docs/SPEC.md).
