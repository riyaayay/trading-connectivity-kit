# Scorecard

Measured on 2026-12-30 on Ubuntu 24.04.5 LTS (`Linux 6.18.33.2-microsoft-standard-WSL2 x86_64`, `gcc 13.3.0`, `clang 18.1.3`, `libquickfix-dev 1.15.1+dfsg-4.1build2`).

## Stage 1 scenarios (`python3 scenarios/run.py --repeat 20`)

| Scenario | Description | Result | Exit | Notes |
| --- | --- | --- | --- | --- |
| F00 | Clean run (fill + rest + cancel) | **20/20** | 0 | |
| F01 | Dropped execution report (`EXCH->GW`) | **20/20** | 1 | |
| F02 | Dropped new order (`GW->EXCH`) | **20/20** | 1 | |
| F03 | Dropped order goes stale (`stale_after_s=2`) | **20/20** | 2 | Post-fix (`17/20` pre-fix due to WSL2 `CLOCK_REALTIME` jumping backward ~2.0 s; see below) |
| F04 | Corrupted checksum (`EXCH->GW`) | **20/20** | 1 | |
| F05 | Lost `journal.bin` after `SIGKILL` | **20/20** | 2 | |
| F06 | Blackholed exchange (`heartbtint=2`) | **20/20** | 1 | |
| F07 | Delayed execution report (`delay_ms=500`) | **20/20** | 1 | |
| F08 | Rejected order (symbol `BAD`) | **20/20** | 1 | |

Summary: pre-fix sweep `passed 8/9` (`177/180`); after monotonic in-process staleness fix, `F03 --repeat 20` passed `20/20` (`9/9` scenarios at `20/20` each across the pre-fix unchanged scenarios and post-fix `F03`).

### Evidence for the 3 `F03` failures

Each failing `F03` run waited `3 s` (`sleep_s 3`), and `CLOCK_MONOTONIC` (`mono_ns`) advanced past `3.0 s` in all three — but `CLOCK_REALTIME` (`ts`) stepped backward by `~2.0 s`, so `now_utc_ms - sent_utc_ms` fell below `stale_after_s=2` and the gateway replayed `O1` instead of marking it `NOT_DELIVERED`:

| Run dir | `mono_ns` delta | `CLOCK_REALTIME` delta | Inferred step |
| --- | --- | --- | --- |
| `runs/20261230T104708411600-F03` | `3.081 s` | `1.034 s` | `-2.047 s` |
| `runs/20261230T104809712322-F03` | `3.121 s` | `1.027 s` | `-2.094 s` |
| `runs/20261230T104837192880-F03` | `3.107 s` | `1.094 s` | `-2.013 s` |

Because §4.4 defines staleness age as *"current UTC minus the original SendingTime. It comes from the journal, so it survives restarts"*, the initial implementation used `CLOCK_REALTIME` for all entries. After confirming the exact WSL2 backward jumps (including a fourth occurrence in `runs/20261230T110314660767-F03`, `-1.994 s`), `gateway/main.cpp` was updated to track monotonic elapsed time for **in-process** sent messages while keeping journal UTC timestamps for entries restored across restarts.

Post-fix re-run (`python3 scenarios/run.py F03 --repeat 20`):

```text
F03 20/20
passed 1/1
```

## Codec fuzzing (`-DKIT_FUZZ=ON`, clang 18.1.3, ASan + UBSan)

- Executed via a temporary throwaway harness linked against `build-fuzz/libfix_codec_fuzz.a` (removed afterward; `tests/fuzz/fuzz_fix.cpp` is reserved for independent review).
- Result: `Done 996467 runs in 61 second(s)`, `average_exec_per_sec: 16335`, `cov: 912`, `ft: 4016`, `peak_rss_mb: 519`, exit `0`, zero crashes or sanitizer findings.

## Fresh-container check (`ubuntu:24.04`)

- **Not run** — `docker` is not installed on this machine (`command -v docker` returned not found).

## Held-out fault combinations (§11)

- **Pending** — to be written and run outside the repository against a frozen commit tag via `python3 scenarios/run.py --holdout-dir <dir>`.

| Case | Result | Exit | Notes |
| --- | --- | --- | --- |
| *(pending)* | — | — | — |

## Stage 2 scenarios (`F09–F11`)

Not yet implemented (M7–M9).
