# Trading Connectivity Kit

When a FIX trading session drops a message, stalls, or loses its journal, support engineers have to answer three questions fast: **what was lost, was it recovered, and why**. This kit pairs a small C++17 FIX 4.4 gateway, a QuickFIX 1.15.1 exchange simulator, a TCP fault-injection proxy, and an independent Python `doctor` tool that reads **only** the runtime logs to diagnose each failure.

Stage 1 (`M0–M6`, FIX side + `doctor` + `F00–F08`) is complete. Stage 2 (`M7–M10`, MoldUDP64/ITCH 5.0 market data adaptor + `F09–F11` + status page + benchmarks) has not started yet.

## Architecture

```text
 gwctl --unix socket--> GATEWAY (C++17) <--TCP--> faultproxy (Py) <--TCP--> sim_exchange (QuickFIX, C++14)
                           | wire.log, events.jsonl, journal.bin, status.json

 doctor.py reads gw/ logs (and optional --peer-log) and never reads faultproxy.jsonl or scenarios/.
```

## One-command install & verify

```bash
./install.sh
```

`install.sh` installs the approved Ubuntu 24.04 packages (`build-essential`, `cmake`, `libquickfix-dev`, `libgtest-dev`, `python3`, `clang`, `libclang-rt-18-dev`, `ca-certificates`, `git`), configures and builds with CMake, runs `ctest`, and runs `python3 scenarios/run.py`.

## Stage 1 Scorecard (measured)

Full details and unedited evidence live in [docs/scorecard.md](docs/scorecard.md).

| Scenario | Fault | Pass rate (`--repeat 20`) | Exit |
| --- | --- | --- | --- |
| F00 | Clean run (fill + rest + cancel) | **20/20** | 0 |
| F01 | Dropped execution report (`EXCH->GW`) | **20/20** | 1 |
| F02 | Dropped new order (`GW->EXCH`) | **20/20** | 1 |
| F03 | Dropped order goes stale (`stale_after_s=2`) | **20/20**\* | 2 |
| F04 | Corrupted checksum (`EXCH->GW`) | **20/20** | 1 |
| F05 | Lost `journal.bin` after `SIGKILL` | **20/20** | 2 |
| F06 | Blackholed exchange (`heartbtint=2`) | **20/20** | 1 |
| F07 | Delayed execution report (`delay_ms=500`) | **20/20** | 1 |
| F08 | Rejected order (symbol `BAD`) | **20/20** | 1 |

\*Pre-fix `F03` scored `17/20` (all 3 misses caused by WSL2 `CLOCK_REALTIME` jumping backward `2.01–2.09 s` during `sleep_s 3` while `mono_ns` advanced `3.08–3.12 s`). After switching in-process staleness age in `gateway/main.cpp` to monotonic elapsed time (keeping journal UTC timestamps across restarts), `python3 scenarios/run.py F03 --repeat 20` scored **20/20**. See [docs/scorecard.md](docs/scorecard.md).

- **Fuzzing (`fix_codec` + ASan/UBSan):** 996,467 runs in 61 s (`16,335 exec/s`), exit `0`, zero crashes (temporary harness; `tests/fuzz/fuzz_fix.cpp` to be added by reviewer).
- **Docker fresh-container check:** **not run** (`docker` is not installed on this machine).
- **Held-out combinations (§11):** **pending** (not yet run).

## Design choices

- **Single process, single thread (`poll()`):** No locks, queues, databases, or message buses.
- **Pure state machines:** `Session`, `OrderStore`, and `plan_resend()` never touch sockets or system clocks, so every protocol and order edge case is a deterministic GTest unit test.
- **Fixed-point prices & minimal JSON:** Prices stay as integer/string decimals (4 decimal places, no float); C++ writes JSON using a tiny escaping helper and never parses JSON.
- **Append-only binary journal (`J1`):** Uses `O_APPEND` and `write(2)` with IEEE CRC-32; outbound messages are journaled **before** `send()`, inbound messages are applied **then** journaled; tail truncation repairs incomplete final writes while mid-file corruption refuses to start (exit `3`).
- **QuickFIX isolation:** Ubuntu 24.04's `libquickfix-dev 1.15.1` uses C++98 dynamic exception specifications removed in C++17, so only `sim_exchange` compiles with C++14 while the gateway uses C++17.
- **Merged GapFills:** Consecutive gap-filled sequence numbers are emitted as a single `SequenceReset-GapFill` (`123=Y`) because probe P8 verified QuickFIX can execute queued orders behind split gap fills.
- **Independent diagnostics:** `doctor.py` uses Python's standard library only and never reads `faultproxy.jsonl`, `replay.jsonl`, scenario files, or expected answers.

## Deliberate limits and out of scope

- **No TLS (FIXS):** The FIX standard requires TLS over TCP; this kit runs on `127.0.0.1` plaintext for local testing.
- **No `fsync` / power-loss durability:** `journal.bin` uses `O_APPEND` + `write(2)` so it survives process crashes (`SIGKILL`), not OS crashes or power loss.
- **No cancel before acknowledgement:** Cancelling an unacknowledged (`PENDING_NEW`) order is refused (`not_cancellable`).
- **A lost replay cannot be seen by the sender:** Probe P9 confirmed QuickFIX does not repeat an unanswered `ResendRequest`; if the gateway's own replay is dropped, the exchange stays stuck and `doctor` surfaces it as `ORDER_UNANSWERED`.
- **Clocks must match to compare two sides:** `--peer-log` latency and transit-delay attribution compare timestamps across logs (on one machine they share a clock; in production, clocks must be synchronized).
- **Also out of scope:** real matching engine, order replace, multiple sessions, daily session schedules, lock-free queues, kernel bypass, feed snapshots, Java, and Scala.

## Running checks

```bash
ctest --test-dir build --output-on-failure
cmake -S . -B build-asan -DKIT_SANITIZE=ON && cmake --build build-asan -j && ctest --test-dir build-asan -R "unit_" --output-on-failure
cmake -S . -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DKIT_FUZZ=ON && cmake --build build-fuzz -j && ./build-fuzz/fuzz_fix -max_total_time=60
python3 scenarios/run.py --repeat 20
```

## Notes

Per-milestone notes live under [docs/notes/](docs/notes/) (`M0.md` through `M6.md`). Specification: [docs/SPEC.md](docs/SPEC.md).
