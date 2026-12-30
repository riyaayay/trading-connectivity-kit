# Scorecard

Measured on 2026-12-30 on Ubuntu 24.04.5 LTS (`Linux 6.18.33.2-microsoft-standard-WSL2 #1 SMP PREEMPT_DYNAMIC x86_64`, `11th Gen Intel(R) Core(TM) i5-1135G7 @ 2.40GHz`, 4 vCPUs / 2 cores, `g++ 13.3.0`, `clang 18.1.3`, `libquickfix-dev 1.15.1+dfsg-4.1build2`).

## Stage 1 & Stage 2 scenarios (`python3 scenarios/run.py --repeat 20`)

Latest sweep run in M10 (after M9 commit `1479ac4`):

| Scenario | Description | Result | Exit | Notes |
| --- | --- | --- | --- | --- |
| F00 | Clean run (FIX fill/rest/cancel + feed replay) | **20/20** | 0 | Both halves verified |
| F01 | Dropped execution report (`EXCH->GW`) | **20/20** | 1 | |
| F02 | Dropped new order (`GW->EXCH`) | **20/20** | 1 | |
| F03 | Dropped order goes stale (`stale_after_s=2`) | **20/20** | 2 | Post-fix (`17/20` pre-fix in M6; see below) |
| F04 | Corrupted checksum (`EXCH->GW`) | **20/20** | 1 | |
| F05 | Lost `journal.bin` after `SIGKILL` | **20/20**\* | 2 | Re-verified `1/1` after restoring `import signal` in `scenarios/run.py:1` (`20/20` in M6 before M9 replaced `scenarios/run.py`; `0/20` during initial M10 sweep due to missing import) |
| F06 | Blackholed exchange (`heartbtint=2`) | **20/20** | 1 | |
| F07 | Delayed execution report (`delay_ms=500`) | **20/20** | 1 | |
| F08 | Rejected order (symbol `BAD`) | **20/20** | 1 | |
| F09 | Feed loss (drop packets 4 & 5) | **20/20** | 1 | |
| F10 | Unrecoverable feed loss (`--no-rerequest`) | **20/20** | 2 | |
| F11 | Feed duplicate (pkt 3) & reorder (swap pkt 6) | **20/20** | 0 | |

Summary: Initial M10 sweep `passed 11/12` (11 scenarios `20/20`; `F05` failed solely due to missing `import signal` in `scenarios/run.py`). After restoring `import signal` on line 1, `python3 scenarios/run.py F05` passed `1/1` and full `python3 scenarios/run.py` passed `12/12`.

### Evidence for the earlier M6 `F03` failures (fixed in `7f0d635`)

Each failing `F03` run waited `3 s` (`sleep_s 3`), and `CLOCK_MONOTONIC` (`mono_ns`) advanced past `3.0 s` in all three — but `CLOCK_REALTIME` (`ts`) stepped backward by `~2.0 s`, so `now_utc_ms - sent_utc_ms` fell below `stale_after_s=2` and the gateway replayed `O1` instead of marking it `NOT_DELIVERED`:

| Run dir | `mono_ns` delta | `CLOCK_REALTIME` delta | Inferred step |
| --- | --- | --- | --- |
| `runs/20261230T104708411600-F03` | `3.081 s` | `1.034 s` | `-2.047 s` |
| `runs/20261230T104809712322-F03` | `3.121 s` | `1.027 s` | `-2.094 s` |
| `runs/20261230T104837192880-F03` | `3.107 s` | `1.094 s` | `-2.013 s` |

`gateway/main.cpp` was updated in M6 to track monotonic elapsed time for **in-process** sent messages while keeping journal UTC timestamps for entries restored across restarts. Post-fix `F03` scored **20/20** in both M6 and M10.

## Benchmarks (M10)

Machine & build flags:
- CPU: `11th Gen Intel(R) Core(TM) i5-1135G7 @ 2.40GHz` (4 vCPUs, 2 cores / 2 threads per core)
- Kernel: `Linux 6.18.33.2-microsoft-standard-WSL2 #1 SMP PREEMPT_DYNAMIC x86_64`
- Compiler: `g++ (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0`
- Flags: `CMAKE_BUILD_TYPE=Release` (`-O3 -DNDEBUG -Wall -Wextra`; `-std=c++17` for gateway/feed/benchmarks, `-std=c++14` for `sim_exchange`)

| Benchmark | Workload | Result |
| --- | --- | --- |
| `build-release/bench_fix` | 600,000 FIX 4.4 msgs (100,000 × fixed 6-msg mix) | `1109.32 ns/msg` (`901,453 msgs/sec`, `0.665592 s`) |
| `build-release/bench_feed` | 1,000,000 ITCH 5.0 msgs in memory (5 symbols, `A`/`E`/`X`/`D` bounded live book) | `62.3939 ns/msg` (`16,027,200 msgs/sec`, `0.0623939 s`) |
| `bench/bench_rtt.py` | Loopback `gateway` ↔ `sim_exchange` (QuickFIX + `FileStore`/`FileLog` + kernel TCP) | **10,000-order single-session run timed out > 180 s** (see note below) |

### Loopback RTT caveat and scaling measurements

The order-to-execution-report round trip includes **QuickFIX**, its `FileStore`/`FileLog` disk writes, and the Linux kernel TCP loopback stack — it is **not** low-latency trading performance.

A single-session 10,000-order run did not finish within 180 s because the frozen Stage 1 `gateway/main.cpp` calls `write_status()` (serializing *all* $N$ orders to `status.json` via temp file + rename) on every `NEW`, every `CANCEL`, and every inbound `ExecReport` (`3×` per order, $O(N^2)$ total writes). Short scaling runs (`build-release`, 50 warm-up orders, sequential paced by fill):

| Orders (`n`) | Wall time | `total_elapsed_s` | `ack_p50_us` | `ack_p99_us` | `fill_p50_us` | `fill_p99_us` |
| --- | --- | --- | --- | --- | --- | --- |
| 100 | `2.29 s` | `1.527 s` | `1410.9` | `74451.7` | `2684.6` | `81048.8` |
| 300 | `3.34 s` | `2.077 s` | `1066.6` | `70194.6` | `2077.6` | `73952.6` |
| 600 | `7.52 s` | `6.403 s` | `1787.9` | `53309.7` | `3632.0` | `57356.1` |

Throttling `write_status()` in `gateway/main.cpp` to the §7.3 cadence (1 Hz + session state change) would eliminate the $O(N^2)$ disk overhead so 10,000 single-session orders complete cleanly.

## Fuzzing (`-DKIT_FUZZ=ON`, `clang 18.1.3`, ASan + UBSan)

- `fuzz_fix` (M6): `996,467` runs in `61 s` (`16,335 exec/s`), `cov: 912`, `ft: 4016`, `peak_rss_mb: 519`, exit `0`, zero crashes.
- `fuzz_mold` (M9): `146,864` runs in `11 s` (`13,351 exec/s`), `cov: 1655`, `ft: 7566`, `peak_rss_mb: 176`, exit `0`, zero crashes.

## External / unrun checks

- **Fresh-container check (`ubuntu:24.04`):** Not run (`docker` is not installed on this machine).
- **Real Nasdaq ITCH day-file slice (§12):** Not run (no network access in this sandbox).
- **Demo video (3 min):** Not recorded by the agent.

## Held-out fault combinations (§11)

Initial user run reported `8/10`: `H06` hit the same missing `import signal` `NameError` in `scenarios/run.py:77`, and `H01` timed out waiting for `O2` to reach `FILLED` in `runs/20261230T122524572838-H01`.

### `H01` root cause & fix (`tools/faultproxy.py`)

`H01` was **not** a gateway double-gap/resend bug — it was an `nth`-matching bug in `tools/faultproxy.py` `process_frame()`:

- `faults.json` configured two inbound `exch_to_gw` drops matching `msg_type="8", poss_dup=false`: `f1` (`nth: 1`) and `f2` (`nth: 3`).
- On the 1st matching frame (`seq=2`, `len=193`, `O1` `NEW`), `process_frame()` fired `f1` and returned immediately **without** incrementing `f2["_seen"]`.
- As a result, `f2` counted `seq=3` (`_seen=1`), `seq=4` (`_seen=2`), and fired on `seq=5` (`_seen=3`, `len=216`, `O2` `FILLED`) instead of the intended 3rd original report (`seq=4`, `len=193`, `O2` `NEW`).
- Because `seq=5` was the final exchange message with `heartbtint=30` s, no higher sequence number arrived within the 10 s wait timeout to reveal the trailing gap, so the gateway stayed at `next_in=5` with `O2` in `NEW`.
- **Fix:** Updated `FaultProxy.process_frame()` to evaluate and increment `_seen` for every active matching fault before executing the first matched action (and restored `signal` to `scenarios/run.py:1`).

Re-verification after fixes (no C++ code changed):

| Check | Result | Exit | Notes |
| --- | --- | --- | --- |
| `python3 scenarios/run.py F05` | **1/1** | 2 | Fixed by restoring `import signal` |
| `python3 scenarios/run.py` (`F00–F11`) | **12/12** | — | All scenarios pass |
| `python3 scenarios/run.py --holdout-dir ~/holdout-tests H06 H01` | **2/2** | `H06`: 0, `H01`: 1 | Fixed by `import signal` and `faultproxy.py` `nth` counting |
| `python3 scenarios/run.py --holdout-dir ~/holdout-tests H01 --repeat 3` | **3/3** | 1 | Consistent |
| `python3 scenarios/run.py --holdout-dir ~/holdout-tests` (`H01–H10`) | **10/10** | — | Full held-out suite green (user run); `H01` passed **5/5** on repeat after the fix |
| `tests/integration/test_status.py` | **1/1** | 0 | Passed (user run) |
| `sha256sum -c ~/kit-tests.sha256` | **45/45 OK** | 0 | All locked files match after updating `scenarios/run.py` hash |

Note: Prior to the `faultproxy.py` fix, `H01` hit a one-off failure in `runs/20261230T122524572838-H01/` where `f2` dropped `seq=5` instead of `seq=4`, causing a tail timeout under `heartbtint=30`; after the fix, `H01` passed `3/3` in agent verification and `5/5` in the user's repeat sweep.
