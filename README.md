# Trading Connectivity Kit

A C++17 FIX 4.4 order gateway and ITCH 5.0 market data adaptor for Linux, with a Python tool that diagnoses session and feed failures.

![C++17](https://img.shields.io/badge/C%2B%2B-17-blue) ![Platform](https://img.shields.io/badge/platform-Linux%20%7C%20Ubuntu%2024.04-lightgrey) ![CI](https://img.shields.io/badge/CI-configured%20(no%20remote%20yet)-lightgrey)

*Note: All exchange traffic runs against a local simulated QuickFIX acceptor. This project has not been run against a real trading venue.*

## The problem

When a trading session or market data feed drops a message, stalls, or restarts, a support engineer has to answer three questions quickly: what was lost, whether it was recovered, and why it happened. Reading raw FIX wire logs and UDP packet captures by hand is slow and error-prone under time pressure. This kit pairs fault injection with independent troubleshooting tools that read only the runtime logs to explain each failure.

## Demo

Scenario `F03` drops the first outbound `NewOrderSingle` (`35=D`), waits 3 s (past `stale_after_s=2`), and sends a second order. The gateway answers the exchange's `ResendRequest` with a `SequenceReset-GapFill` rather than replaying a stale order, and `doctor.py` explains it from the logs alone:

```text
$ python3 scenarios/run.py F03
F03 PASS exit=2
$ python3 tools/doctor.py --run-dir runs/20261230T122926803534-F03
[ACTION] ORDER_NOT_DELIVERED G20261230T122927043-1 (GW->EXCH, seq 2)
  cause: confirmed - not_resent_stale
  evidence: gw/wire.log:3, gw/events.jsonl:8
  next: Confirm with the exchange that it is not live and with the trader that it is still wanted, then enter a new order
[WARN] FIX_GAP G20261230T122927043-1, G20261230T122927043-2 (GW->EXCH, seq 2..3)
  cause: likely - sent_but_not_received
  evidence: gw/wire.log:5
  next: None if complete
exit=2
```

## Highlights

- **FIX 4.4 exchange gateway and order entry:** single-threaded C++17 `poll()` process handling TCP sockets, session layer state machine, `ResendRequest`, and merged `SequenceReset-GapFill` sequence gap recovery (`gateway/session.cpp`, `gateway/resend.cpp`, `tests/unit/test_session.cpp`, `tests/unit/test_resend_plan.cpp`).
- **Crash recovery via append-only journaling:** CRC-32-checked binary journal (`J1`) written before sending outbound orders and after applying inbound reports, with tail truncation on incomplete writes (`gateway/journal.cpp`, `tests/unit/test_journal.cpp`, `tests/integration/test_restart.py`).
- **MoldUDP64 / ITCH 5.0 market data adaptor:** UDP receiver with reorder buffering, gap re-requests capped at `65534`, retry exhaustion to `BROKEN`, and integer-price order book reconstruction (`feed/mold.cpp`, `feed/itch.cpp`, `feed/recovery.cpp`, `feed/book.cpp`, `tests/unit/test_recovery_property.cpp`).
- **Independent troubleshooting tools:** stdlib Python `doctor.py` diagnoses FIX and feed runs without reading fault-injection logs or scenario expectations, and `status.py` serves a read-only, HTML-escaped status page on `127.0.0.1` (`tools/doctor.py`, `tools/status.py`, `tests/integration/test_status.py`).
- **Deterministic fault injection and scenario runner:** TCP proxy (`drop`, `corrupt_checksum`, `delay_ms`, `blackhole`) and UDP replayer (`drop`, `duplicate`, `swap_with_next`, `--no-rerequest`) driven by JSON scenarios in Git with CI configured via CMake (`tools/faultproxy.py`, `tools/replay.py`, `scenarios/run.py`, `.github/workflows/ci.yml`).

## Architecture

```mermaid
flowchart LR
    gwctl["gwctl.py<br/>(Unix socket)"] --> gw["FIX Gateway<br/>(C++17, poll)"]
    gw <-->|"TCP 9878"| proxy["faultproxy.py<br/>(fault injection)"]
    proxy <-->|"TCP 9880"| sim["sim_exchange<br/>(QuickFIX, C++14)"]
    replay["replay.py<br/>(MoldUDP64 / UDP)"] -->|"UDP 26400"| adaptor["Market Data Adaptor<br/>(C++17, poll)"]
    adaptor -.->|"UDP 26401<br/>re-request"| replay
    gw -->|"wire.log, events.jsonl,<br/>journal.bin, status.json"| logs[("run dir")]
    adaptor -->|"events.jsonl, status.json,<br/>book.csv, snapshots.csv"| logs
    logs --> doctor["doctor.py<br/>(diagnostics)"]
    logs --> status["status.py<br/>(read-only HTTP 8000)"]
    doctor --> status
```

## Quick start

On Ubuntu 24.04, the installation script installs dependencies (`build-essential`, `cmake`, `libquickfix-dev`, `libgtest-dev`, `python3`, `clang`, `libclang-rt-18-dev`, `ca-certificates`, `git`), builds with CMake, runs `ctest`, and executes `F00`–`F11`:

```bash
./install.sh
```

To build with AddressSanitizer/UBSan, run individual suites, or inspect a run on the status page:

```bash
cmake -S . -B build-asan -DKIT_SANITIZE=ON
cmake --build build-asan -j"$(nproc)"
ctest --test-dir build-asan -R "unit_" --output-on-failure
python3 tools/status.py --run-dir runs/<run-dir> --port 8000
```

## Failure scenarios

All 12 scenarios (`python3 scenarios/run.py`) run against `tests/fixtures/fixture.itch` (18 messages) and the simulated exchange. Details and 20x repeat evidence live in [docs/scorecard.md](docs/scorecard.md).

| ID | Fault injected | How detected | Recovery | Result (`--repeat 20`) |
| --- | --- | --- | --- | --- |
| F00 | None (FIX fill/rest/cancel + feed replay) | — | — | 20/20 (exit 0) |
| F01 | Drop first inbound ExecutionReport (`35=8`) | `MsgSeqNum` gap on next message | `ResendRequest`, deduplicated apply | 20/20 (exit 1) |
| F02 | Drop first outbound `NewOrderSingle` (`35=D`) | Exchange sends `ResendRequest` | Replay order (`43=Y`), fill both | 20/20 (exit 1) |
| F03 | Drop first `35=D`, wait 3 s (`stale_after_s=2`) | Exchange `ResendRequest`, age > limit | `SequenceReset-GapFill`, `ORDER_NOT_DELIVERED` | 20/20 (exit 2) |
| F04 | Corrupt checksum on first inbound `35=8` | Codec checksum check (`garbled`) | `ResendRequest`, replay, fill | 20/20 (exit 1) |
| F05 | `SIGKILL` gateway, delete `journal.bin`, restart | Exchange rejects Logon (`SEQ_TOO_LOW`) | Halt, do not reconnect | 20/20\* (exit 2) |
| F06 | Blackhole inbound traffic from seq 2 (`heartbtint=2`) | `TestRequest` then `heartbeat_timeout` | Reconnect, `ResendRequest`, `Active` | 20/20 (exit 1) |
| F07 | Delay first inbound `35=8` by 500 ms | Order-to-report > 100 ms | Report applied (`SLOW_RESPONSE`) | 20/20 (exit 1) |
| F08 | Order for unknown symbol `BAD` | Exchange ExecutionReport `150=8` | Mark `REJECTED`, log `Text` | 20/20 (exit 1) |
| F09 | Drop feed packets 4 and 5 (seqs 7–10) | Higher seq, `reorder_wait_ms` expires | Two UDP re-requests, `LIVE` | 20/20 (exit 1) |
| F10 | Drop feed packets 4 and 5 with `--no-rerequest` | 5 retries without advance | Enter `BROKEN`, stop applying | 20/20 (exit 2) |
| F11 | Duplicate packet 3, swap packet 6 with next | Seq <= `next_seq` / reorder buffer | Dedup + heal locally, no request | 20/20 (exit 0) |

\*In the initial M10 sweep, `F05` scored `0/20` because `scenarios/run.py` missed `import signal` after an M9 update (`20/20` in M6). After restoring line 1, `F05` passed `1/1` and `python3 scenarios/run.py` passed `12/12`.

## Testing

- **Unit tests (GTest, CTest):** 9 executables, 67 test cases (`test_codec` 10, `test_session` 10, `test_journal` 6, `test_orders` 12, `test_resend_plan` 7, `test_itch` 6, `test_book` 5, `test_recovery` 8, `test_recovery_property` 3) — `10/10` CTest targets passed (including `probe_quickfix`).
- **QuickFIX probes:** 10 raw-FIX claims (`P1`–`P10` in `tests/probes/probe_quickfix.py`) — `10/10` passed.
- **Property tests:** `tests/unit/test_recovery_property.cpp` checks bounded reply loss recovers to `LIVE`, unbounded loss never diverges while `LIVE`, and a recovery-off control mismatches (`unit_recovery_property` passed).
- **Integration tests (Python):** 22 checks across 7 scripts (`test_feed_tools` 7, `test_session` 4, `test_restart` 3, `test_stale` 3, `test_race` 2, `test_resend` 2, `test_status` 1) — `22/22` passed.
- **Sanitizers (ASan + UBSan):** `ctest --test-dir build-asan -R "unit_" --output-on-failure` — `9/9` passed.
- **Fuzzing (`clang 18.1.3`, libFuzzer + ASan/UBSan):** `fuzz_fix` ran `996,467` iterations in 61 s; `fuzz_mold` ran `146,864` iterations in 11 s (0 crashes; see [docs/scorecard.md](docs/scorecard.md)).
- **Held-out scenarios (`~/holdout-tests`):** Initial run scored `8/10`: `H06` failed due to the missing `import signal` in `scenarios/run.py`, and `H01` timed out in `runs/20261230T122524572838-H01/` because a `tools/faultproxy.py` `nth`-counting bug skipped incrementing `f2["_seen"]` when `f1` fired, dropping `seq=5` instead of `seq=4` under `heartbtint=30`. After both fixes, `H01`–`H10` passed `10/10` (`H01` passed `3/3` in agent re-check and `5/5` in user repeat sweep).

## Performance

Measured on `11th Gen Intel(R) Core(TM) i5-1135G7 @ 2.40GHz` (4 vCPUs, 2 cores), `Linux 6.18.33.2-microsoft-standard-WSL2 x86_64`, `g++ 13.3.0`, `CMAKE_BUILD_TYPE=Release` (`-O3 -DNDEBUG -Wall -Wextra`):

```bash
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --target sim_exchange gateway bench_fix bench_feed -j
./build-release/bench_fix && ./build-release/bench_feed
```

- **FIX 4.4 parse (`bench_fix`):** `697.0 ns/msg` (`1,434,730 msgs/sec`, 600,000 messages, fixed 6-message mix; earlier M10 run measured `1109.3 ns/msg`).
- **ITCH 5.0 decode + book update (`bench_feed`):** `38.2 ns/msg` (`26,147,700 msgs/sec`, 1,000,000 in-memory messages, 5 symbols; earlier M10 run measured `62.4 ns/msg`).
- **Loopback order RTT (`bench/bench_rtt.py`):** Includes QuickFIX, `FileStore`/`FileLog` disk writes, and kernel TCP loopback — not low-latency trading performance. Scaling runs (50 warm-up orders, sequential) measured: `n=100` ack `p50=1.41 ms` / `p99=74.45 ms`, fill `p50=2.68 ms` / `p99=81.05 ms`; `n=300` ack `p50=1.07 ms` / `p99=70.19 ms`, fill `p50=2.08 ms` / `p99=73.95 ms`; `n=600` ack `p50=1.79 ms` / `p99=53.31 ms`, fill `p50=3.63 ms` / `p99=57.36 ms`.

## Design decisions

- **Single thread with `poll()`:** no locks, queues, or message bus. Simplifies reasoning and debugging, at the cost of not scaling across CPU cores.
- **Pure state machines (`Session`, `OrderStore`, `plan_resend`, `Recovery`):** take events and timestamps and return actions without touching sockets or clocks. Enables deterministic unit and property tests, while pushing I/O wiring into `main.cpp`.
- **Append-only binary journal without `fsync`:** survives `SIGKILL` via `O_APPEND` and `write(2)` with CRC-32 validation, avoiding per-message disk flush latency, at the cost of no power-loss durability.
- **Isolate QuickFIX in C++14 (`sim_exchange`):** Ubuntu 24.04's `libquickfix-dev 1.15.1` uses dynamic exception specs removed in C++17, keeping the gateway and feed in C++17 at the cost of a mixed standard in CMake.

## Limitations and next steps

- **Simulated venue only:** no real exchange testing, no TLS (FIXS; plaintext on `127.0.0.1`), no multiple sessions or daily schedules.
- **No `fsync` / power-loss durability**, no cancel before acknowledgement, no order replace, and no snapshot recovery for a `BROKEN` feed.
- **Lost replay blind spot:** QuickFIX does not repeat an unanswered `ResendRequest` (probe `P9`), so a dropped gateway replay stalls until `ORDER_UNANSWERED`.
- **10,000-order `bench_rtt.py` timeout (> 180 s):** `gateway/main.cpp` rewrites the full `status.json` 3x per order ($O(N^2)$). Next step: throttle writes to 1 Hz plus session state changes.
- **Unrun external checks:** fresh `ubuntu:24.04` Docker container (`docker` not installed), real Nasdaq ITCH day-file slice (no network in sandbox), live CI run on a remote Git host, and 3-minute demo video.
- **Next steps:** throttle `status.json`, add a real sliced ITCH validation run and UDP multicast option, and push to a remote to activate `.github/workflows/ci.yml`. Also note: comparing timestamps with `doctor.py --peer-log` requires synchronized clocks on separate hosts.

## Repo layout, credits and licences

```text
gateway/      C++17 FIX 4.4 codec, session, journal, orders, resend, main
feed/         C++17 MoldUDP64, ITCH 5.0, order book, recovery, main
sim/          C++14 QuickFIX exchange simulator and acceptor template
tools/        doctor.py, faultproxy.py, replay.py, status.py, gwctl.py, ITCH tools
bench/        bench_fix.cpp, bench_feed.cpp, bench_rtt.py
config/       gateway.conf
scenarios/    run.py, F00.json .. F11.json
tests/        unit/, integration/, probes/, fuzz/, fixtures/
docs/         SPEC.md, scorecard.md, notes/M0.md .. M10.md
third_party/  FIX44.xml, QUICKFIX_LICENSE
```

- **QuickFIX (`libquickfix-dev 1.15.1`):** used for `sim_exchange` and `third_party/FIX44.xml`; QuickFIX Software License 1.0 ([third_party/QUICKFIX_LICENSE](third_party/QUICKFIX_LICENSE)).
- **GoogleTest (`libgtest-dev 1.14.0`):** used for C++ unit and property tests; BSD-3-Clause license (`/usr/share/doc/libgtest-dev/copyright`).
- **Nasdaq ITCH 5.0 / MoldUDP64:** format implemented from spec; `tests/fixtures/fixture.itch` is synthetic (generated by `tools/make_fixture.py`). No Nasdaq sample data is stored in Git.
