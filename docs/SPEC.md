# Trading connectivity kit: build specification

Version 2, 30 December 2026. Written for a coding agent. It replaces the December 2026 implementation plan.

## 0. Rules for the agent

1. Work on **one milestone at a time**, in order. Do not create files or code that belong to a later milestone.
2. **Never weaken, skip or delete a test to make it pass.** This includes loosening an expected output, raising a timeout to hide a race, and marking a test disabled. If you think a test or this document is wrong, stop, show the evidence and ask.
3. **Ask before adding a dependency.** The approved list is: `build-essential cmake libquickfix-dev libgtest-dev python3 clang libclang-rt-18-dev ca-certificates git`. Python uses the standard library only.
4. **Stop after each milestone.** Show the exact commands you ran and their unedited output. Then explain the code in plain language: what each file does, why it is designed that way, what breaks if it is removed, and three questions an interviewer might ask, with answers. Save this as `docs/notes/M<n>.md`. Wait for approval.
5. Do not write benchmark numbers, pass rates or results that you did not produce by running something in this repository.
6. `doctor.py` must **never** read `faultproxy.jsonl`, `replay.jsonl`, scenario files or any expected answer.
7. Never open, search or ask about a directory passed as `--holdout-dir`.
8. Never commit Nasdaq data.
9. If QuickFIX or the kernel behaves differently from this document, report it. Do not silently work around it.

## 1. Goal, scope and architecture

The kit lets a support engineer answer three questions after a session or feed breaks: **what was lost, was it recovered, and why**. It has a C++17 FIX gateway, a C++17 market data adaptor, and a Python `doctor`. The headline result is a scorecard: faults injected on purpose, and whether `doctor` diagnosed each one correctly.

The target role is the [FlexTrade Associate Software Engineer post](https://careers.flextrade.com/o/associate-software-engineer-2) (C/C++, Python, Linux).

**Stage 1 (minimum version, can go on a resume): M0 to M6.** FIX side, `doctor`, scenarios F0 to F8.
**Stage 2: M7 to M10.** Market data adaptor, F9 to F11, status page, benchmarks, video.

```
 gwctl --unix socket--> GATEWAY (C++17) <--TCP--> faultproxy (Py) <--TCP--> sim_exchange (QuickFIX, C++14)
                           | wire.log, events.jsonl, journal.bin, status.json

 replay.py --MoldUDP64/UDP--> ADAPTOR (C++17)
      ^------ re-request -------|  events.jsonl, status.json, book.csv, snapshots.csv

 doctor.py reads the logs.   status.py shows status.json and findings (read-only).
```

Design rules:

- Each C++ program is one process and one thread using `poll()`. No locks, queues, database or message bus.
- Session and recovery logic never touches a socket or a clock. It takes a message and a time, and returns actions. Every edge case is then a unit test.
- Prices are integers with 4 decimal places. No floating point.
- Programs talk to tools through files. `gwctl` uses the gateway's unix socket.
- No third-party C++ JSON library. C++ writes JSON with its own small escaping writer and never parses JSON.

**Out of scope** (list these in the README as deliberate limits): a real matching engine, order replace, TLS, multiple sessions, daily session schedules, lock-free queues, kernel bypass, feed snapshots, Java and Scala. Also out: cancelling an order that is not yet acknowledged, chunked resend ranges, and surviving power loss (no fsync).

The FIX standard requires TLS over TCP (FIXS). This kit runs on localhost without it. Say so in the README.

### Repository layout

```
gateway/    fix_codec  session  journal  orders  main
feed/       mold  itch  book  recovery  main
sim/        sim_exchange.cpp  acceptor.cfg.template          (C++14)
tools/      doctor.py  faultproxy.py  replay.py  slice_itch.py  make_fixture.py
            ref_book.py  gwctl.py  status.py
config/     gateway.conf
scenarios/  run.py  F00.json ... F11.json
tests/      unit/  integration/  probes/  fixtures/
docs/       notes/  scorecard.md
third_party/FIX44.xml  third_party/QUICKFIX_LICENSE
install.sh  CMakeLists.txt  README.md  .gitignore   (ignores build/ runs/ data/)
```

Copy `FIX44.xml` and the licence from the [QuickFIX v1.15.1 tag](https://github.com/quickfix/quickfix/tree/v1.15.1) (`spec/FIX44.xml`, `LICENSE`). The Ubuntu dev package does not include the XML.

## 2. References

| Topic | Source | Checked how |
| --- | --- | --- |
| FIX session layer (FIX.4.4 uses the "FIX4" profile) | [FIX Session Layer, June 2020](https://www.fixtrading.org/wp-content/uploads/download-manager-files/FIX_Session_Layer_June_2020.pdf), sections 4.3 to 4.8 | Read |
| FIX 4.4 fields | `third_party/FIX44.xml` | Required fields extracted by script |
| FIX 4.4 order state matrices | [OnixS Appendix D](https://www.onixs.biz/fix-dictionary/4.4/app_d.html), [B.1.c](https://www.onixs.biz/fix-dictionary/4.4/app_dB.1.c.html) (third-party copy) | Excerpts only |
| MoldUDP64 | [Nasdaq MoldUDP64 1.00](https://www.nasdaq.com/docs/moldudp64specv1.00.pdf) | **Full Nasdaq PDF not opened.** Layout read in [Japannext's MoldUDP64 spec](https://www.japannext.co.jp/pub_data/pub_onboarding/JNX_MoldUDP64_Specification_1.01.pdf); confirm against Nasdaq's in M7 |
| ITCH 5.0 | [Nasdaq TotalView-ITCH 5.0](https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHSpecification.pdf) | Read |
| Day file framing | [Nasdaq BinaryFILE 1.00](https://nasdaqtrader.com/content/technicalSupport/specifications/dataproducts/binaryfile.pdf) | Excerpts |
| QuickFIX settings | [QuickFIX 1.15.1 configuration](https://sources.debian.org/data/main/q/quickfix/1.15.1%2Bdfsg-4/doc/html/configuration.html) | Excerpts, plus package headers |

Statements marked **(probe)** were observed while writing this document, with a throwaway raw Python client against Ubuntu 24.04's `libquickfix-dev 1.15.1+dfsg-4.1build2`. They are not facts about your build until the matching test in M0 passes.

## 3. Command lines, ports and files

All sockets bind to `127.0.0.1`.

| Item | Value |
| --- | --- |
| Simulator (acceptor) | TCP 9880, CompID `EXCH` |
| Fault proxy | TCP 9878, forwards to 9880 |
| Gateway (initiator) | CompID `GW`, connects to 9878 |
| Feed data | UDP 26400 |
| Re-request server | UDP 26401 |
| Status page | HTTP 8000 |
| MoldUDP64 session | `KIT0000001` (10 ASCII bytes) |

### Programs

```
build/sim_exchange <run-dir>/acceptor.cfg

build/gateway --config config/gateway.conf --run-dir DIR
    [--port N] [--heartbtint S] [--stale-after S] [--cancel-stale-after S]
    [--resend-timeout S] [--resend-retries N] [--reset-seq]
    exit: 0 clean stop, 2 stopped while Halted, 3 startup or internal error

build/adaptor --run-dir DIR [--listen 127.0.0.1:26400] [--rerequest 127.0.0.1:26401]
    [--expect-seq 1] [--reorder-wait-ms 50] [--retry-ms 200] [--max-requests 5]
    [--rcvbuf 4194304]
    exit after end of session: 0 complete, 2 BROKEN, 3 error

tools/faultproxy.py --listen 127.0.0.1:9878 --upstream 127.0.0.1:9880 --faults F.json --run-dir DIR

tools/replay.py --input FILE.itch --run-dir DIR [--data HOST:PORT] [--rerequest HOST:PORT]
    [--session KIT0000001] [--pps 2000] [--max-payload 1400] [--max-msgs-per-packet 0]
    [--faults F.json] [--no-rerequest] [--linger 3]

tools/slice_itch.py --input DAY.gz --symbols AAPL,MSFT,AMZN,INTC,QQQ --until 10:00:00 --out data/slice.itch
tools/make_fixture.py --out tests/fixtures/fixture.itch
tools/ref_book.py --input FILE.itch [--upto N] --out book_ref.csv --snapshots snap_ref.csv
tools/doctor.py --run-dir DIR [--peer-log FILE] [--json]
    exit: 0 clean or info only, 1 warn, 2 action needed, 3 doctor could not run
tools/status.py --run-dir DIR --port 8000
scenarios/run.py [F00 F01 ...] [--repeat N] [--holdout-dir DIR] [--keep]
```

Python's `argparse` exits with 2 on a usage error and an unhandled exception exits with 1. Both collide with `doctor`'s meanings. Override `ArgumentParser.error` and wrap `main` so that every tool failure exits 3.

### config/gateway.conf

One `key=value` per line. Flags override the file.

```
host=127.0.0.1
port=9878
sender_comp_id=GW
target_comp_id=EXCH
heartbtint=30
stale_after_s=10
cancel_stale_after_s=0
resend_timeout_s=5
resend_retries=2
```

### Run directory

```
runs/<UTC yyyymmddThhmmss>-<name>/
  gateway.conf  acceptor.cfg  faults.json
  gw/    wire.log  events.jsonl  journal.bin  status.json  gw.sock
  exch/  store/  log/
  feed/  events.jsonl  status.json  book.csv  snapshots.csv
  faultproxy.jsonl  replay.jsonl  doctor.json
```

Every scenario run gets a new directory, so the simulator's store is always clean. A unix socket path can be at most 107 bytes. Check this at startup and fail with a clear message.

### gwctl and the socket protocol

```
tools/gwctl.py --run-dir DIR new SYMBOL BUY|SELL QTY PRICE
tools/gwctl.py --run-dir DIR cancel CLORDID
tools/gwctl.py --run-dir DIR status
tools/gwctl.py --run-dir DIR logout      # log out and stay out
tools/gwctl.py --run-dir DIR logon       # connect again after logout
tools/gwctl.py --run-dir DIR stop        # log out if connected, then exit
exit: 0 accepted, 1 refused by gateway, 3 usage error or gateway unreachable
```

Stream socket, mode 0600, one request per connection. The request is one line of at most 512 bytes; the reply is one JSON line, then the gateway closes.

```
-> NEW ACME BUY 50 10.0000\n
<- {"ok":true,"cl_ord_id":"G20261230T101112123-1"}\n
-> CANCEL G20261230T101112123-9\n
<- {"ok":false,"error":"unknown_order"}\n
```

Other verbs: `STATUS` (reply is the status.json object), `LOGOUT`, `LOGON`, `STOP`. Errors: `session_not_active`, `unknown_order`, `not_cancellable`, `cancel_already_pending`, `bad_request`, `journal_write_failed`.

## 4. FIX contracts

### 4.1 Codec

- A frame is `8=FIX.4.4`, `9=BodyLength`, the body starting with `35=`, then `10=` plus a 3 digit byte sum mod 256. Fields end with byte 0x01 (SOH).
- Feed bytes into a buffer; get back zero or more whole messages and zero or more garbled reports.
- Garbled means: wrong first, second or third tag, wrong BodyLength, or wrong checksum. Report it, do **not** advance the sequence, and resynchronise at the next `8=FIX`.
- A BodyLength that is too large must not swallow later messages: if a complete `10=ddd<SOH>8=FIX` appears before the claimed end, report a length error.
- Cap a frame at 64 KiB.

### 4.2 Messages

`0` Heartbeat, `1` TestRequest, `2` ResendRequest, `3` Reject, `4` SequenceReset, `5` Logout, `A` Logon, `D` NewOrderSingle, `F` OrderCancelRequest, `8` ExecutionReport, `9` OrderCancelReject, `j` BusinessMessageReject.

Required fields, from `FIX44.xml`. Every message also needs 8, 9, 35, 49, 56, 34, 52.

| Type | Required tags |
| --- | --- |
| Logon | 98=0, 108 |
| TestRequest | 112 |
| ResendRequest | 7, 16 |
| SequenceReset | 36 (123=Y for gap fill) |
| Reject | 45 |
| NewOrderSingle | 11, 55, 54, 60, 38, 40=2, 44 |
| OrderCancelRequest | 41, 11, 55, 54, 60, 38 |
| ExecutionReport | 37, 17, 150, 39, 55, 54, 151, 14, 6 |
| OrderCancelReject | 37, 11, 41, 39, 434 |
| BusinessMessageReject | 372, 380 |

A retransmission keeps its MsgSeqNum, adds `43=Y` and `122=<original 52>`, has a new `52`, and recomputed `9` and `10`.

### 4.3 Session rules

States: `Disconnected`, `LogonSent`, `Active`, `Recovering`, `LogoutSent`, `Halted`. `Halted` means a person is needed: no automatic reconnect.

**Send no application message until the peer's Logon reply has arrived.** The standard says so, and (probe) QuickFIX leaves data that arrives in the same read as the Logon unprocessed until more data arrives.

Check each inbound frame in this order:

| # | Condition | Action |
| --- | --- | --- |
| 1 | Garbled | Log it (7.2). Nothing else |
| 2 | Wrong BeginString or CompIDs | Logout with Text, disconnect, `Halted` |
| 3 | Logout received in `LogonSent` (any sequence number) | Logon refused: event `logon_refused` with Text, disconnect, `Halted`. No ResendRequest |
| 4 | SequenceReset without `123=Y` | Ignore its own sequence number. If NewSeqNo >= expected, set expected. If lower, send Reject (373=5) and raise `action_needed`. Never lower expected |
| 5 | Sequence higher than expected | See below |
| 6 | Sequence lower, `43=Y` | Ignore |
| 7 | Sequence lower, no `43=Y` | Logout `MsgSeqNum too low, expecting X but received Y`, disconnect, `Halted` |
| 8 | Sequence as expected | Process, then expected + 1. A gap fill instead sets expected to NewSeqNo, which must be greater than its own sequence, else Reject |

Higher than expected:

| Message | Action |
| --- | --- |
| Logon (reply) | Accept the logon, then send ResendRequest |
| ResendRequest | Answer it first, then send your own, to avoid deadlock |
| Logout while `Active` or `Recovering` | Send ResendRequest, wait up to `resend_timeout_s` for the gap to fill, then send the Logout reply |
| Logout while `LogoutSent` | Treat as the acknowledgement and disconnect |
| Anything else, including a gap fill | If not already `Recovering`, send ResendRequest (BeginSeqNo = expected, EndSeqNo = 0). Discard the message; the peer will replay it |

**Recovery and its timeout.** `target` is the highest sequence number seen above expected. `Recovering` ends when expected > target (event `recovery_complete`).

- If expected has not advanced for `resend_timeout_s` (default 5), send ResendRequest again from the current expected. This is a new message with a new sequence number.
- Any advance resets the timer and the retry count.
- After `resend_retries` (default 2) retries without progress: Logout `ResendRequest not satisfied`, disconnect, `Halted`, event `action_needed` with reason `recovery_failed`.

(probe) QuickFIX answers a repeated ResendRequest again, but itself **never** repeats one. If the gateway's own replay is lost, the exchange stays stuck and the gateway cannot tell. `doctor` sees this as unanswered orders.

**Timers.**

| Event | Action |
| --- | --- |
| Nothing sent for HeartBtInt | Heartbeat |
| TestRequest received | Heartbeat echoing 112 |
| Nothing received for 1.2 x HeartBtInt | TestRequest |
| Nothing received for 2.4 x HeartBtInt | Logout with Text, disconnect, event `heartbeat_timeout`, reconnect with backoff 1, 2, 4 ... 30 s |
| Own Logout not acknowledged for 2 x HeartBtInt | Disconnect |
| TCP closed unexpectedly | `Disconnected`, reconnect with backoff |

### 4.4 Answering a ResendRequest

Decide every message in the range first, using one "now", then send.

| Message at that sequence number | Action |
| --- | --- |
| NewOrderSingle, order still `PENDING_NEW`, age < `stale_after_s` | Replay |
| NewOrderSingle, order still `PENDING_NEW`, age >= `stale_after_s` | Gap fill; mark `NOT_DELIVERED` |
| NewOrderSingle for an order that already has any execution report | Gap fill; **no state change**; event `resend_skipped_acknowledged`. Replaying it to a peer that lost its state could create a second order |
| OrderCancelRequest still pending | Replay, unless `cancel_stale_after_s` > 0 and it is older. Then see 4.6 |
| OrderCancelRequest already answered, any session message, Reject | Gap fill |

- Age is current UTC minus the original SendingTime. It comes from the journal, so it survives restarts.
- **Every run of consecutive gap-filled sequence numbers must be exactly one SequenceReset**, whatever mix of orders and session messages it covers. (probe) QuickFIX holds on to messages that arrived ahead of a gap. If the gap fill over a held order is split, QuickFIX executes that order even though you filled over it. One SequenceReset covering it does not.
- Write the `NOT_DELIVERED` journal record **before** sending the gap fill.
- "Not delivered" is the gateway's decision not to resend. The exchange can still hold a copy. Any later execution report wins (4.5).

The standard allows skipping aged orders with a gap fill (section 4.8.3 of the session layer spec).

### 4.5 Order state table

Each order stores `exec_state` (`PENDING_NEW`, `NEW`, `PARTIAL`, `FILLED`, `CANCELED`, `REJECTED`, `NOT_DELIVERED`) and an optional pending cancel. The **shown** state is `PENDING_CANCEL` when a cancel is pending and `exec_state` is `NEW` or `PARTIAL`; otherwise `exec_state`. "Restore the previous state" then means "clear the pending cancel", and fills received meanwhile are kept.

Drive state from ExecType (150), CumQty (14) and LeavesQty (151), not OrdStatus (39): FIX lets OrdStatus stay `Pending Cancel` while fills arrive.

| Event | Allowed when | New exec_state | Pending cancel | Extra |
| --- | --- | --- | --- | --- |
| `new` command | session `Active` | `PENDING_NEW` | none | |
| `cancel` command | `NEW` or `PARTIAL`, none pending | unchanged | set | Refuse otherwise |
| 150=0 New | `PENDING_NEW` | `NEW` | unchanged | Ignore in later states |
| 150=A or 150=6 | any | unchanged | unchanged | Information only |
| 150=F, LeavesQty > 0 | `PENDING_NEW`, `NEW`, `PARTIAL` | `PARTIAL` | **stays** | Fill while cancel pending |
| 150=F, LeavesQty = 0 | same | `FILLED` | stays until the reject arrives | |
| 150=4 Canceled | `NEW`, `PARTIAL` | `CANCELED` | cleared | Match on tag 41 |
| 150=8 Rejected | `PENDING_NEW` | `REJECTED` | none | |
| OrderCancelReject, 102=0 too late | any | unchanged | cleared | If still `NEW`/`PARTIAL`: `order_state_disputed`, action |
| OrderCancelReject, 102=1 unknown | any | unchanged | cleared | If still `NEW`/`PARTIAL`: `order_state_disputed`, action. Never mark `REJECTED` |
| OrderCancelReject, other | any | unchanged | cleared | Reject finding |
| Session or business reject of the order | `PENDING_NEW` | `REJECTED` | none | Match on RefSeqNum (45) |
| Stale order in a resend | `PENDING_NEW` | `NOT_DELIVERED` | none | `order_not_delivered`, action |
| Stale cancel in a resend | cancel pending | **unchanged** | cleared | `cancel_not_delivered`, action |
| Any execution report for a `NOT_DELIVERED` order | | per the report | | `unexpected_execution`, action |
| 150=F for `CANCELED` or `REJECTED` | | per CumQty/LeavesQty | | `unexpected_execution`, action |
| Report with an ExecID already applied | | ignored | | |
| Report for an unknown ClOrdID | | no order created | | `unknown_order`, action |

**ClOrdIDs** are `G<UTC process start, yyyymmddThhmmssmmm>-<counter>`, shared by orders and cancels. The start time makes them unique across restarts even if the journal is deleted, as long as the clock does not go backwards.

### 4.6 Do cancels expire?

**Default: no** (`cancel_stale_after_s=0`).

- A late new order creates risk. A late cancel only removes risk.
- It names one order by ClOrdID, so it cannot hit anything else.
- The worst late outcome is a harmless "too late to cancel". The worst outcome of dropping it is a live order that the trader thinks is gone.

The setting exists for a venue whose rules require expiry. When it expires a cancel: gap fill it, clear the pending cancel, keep the order's `exec_state`, and raise `cancel_not_delivered` ("the original order is still live") as an urgent finding. Never mark the order `NOT_DELIVERED`.

### 4.7 Journal

`journal.bin` is append-only. Open with `O_APPEND` and write with `write(2)`: no `FILE*`, `ofstream` or other user-space buffer. Loop on partial writes and `EINTR`.

| Offset | Size | Field (integers little-endian) |
| --- | --- | --- |
| 0 | 2 | magic `J1` |
| 2 | 1 | type: 1 OUT, 2 IN, 3 MARK, 4 RESET |
| 3 | 1 | zero |
| 4 | 4 | payload length, at most 65536 |
| 8 | 8 | UTC, nanoseconds since the epoch |
| 16 | 4 | next outbound sequence after this record |
| 20 | 4 | next inbound sequence after this record |
| 24 | n | payload |
| 24+n | 4 | CRC-32 (IEEE, same as zlib) of bytes 0 to 23+n |

OUT and IN payloads are raw FIX frames. MARK is text: `NOT_DELIVERED <ClOrdID>` or `CANCEL_NOT_DELIVERED <ClOrdID>`. RESET is empty.

Order of work:

- **Outbound:** append, check that `write` succeeded, then `send`. If the append fails, do not send; go to `Halted`.
- **Inbound:** apply, then append. A crash between the two means the peer is asked to resend, and ExecID deduplication makes that safe.
- Retransmissions are not journaled. Discarded and garbled messages are not journaled.

Restart replays the records through the same order logic and takes sequence numbers from the last good record.

Partial record: if the file ends inside a header or payload, or the last record fails its CRC, truncate the file to the last good record (`ftruncate`) and log `journal_truncated`. A bad magic, CRC or length **followed by more data** is corruption: refuse to start (exit 3). If there is no journal, log `journal_created`.

This survives a process crash, because the bytes are in the kernel. It does not survive power loss.

`--reset-seq` sends `141=Y` with MsgSeqNum 1, writes a RESET record, and raises `action_needed` for every `PENDING_NEW` order. It is never automatic.

For tests only: if `GW_CRASH_AFTER_JOURNAL=<seq>` is set, call `raise(SIGKILL)` after journaling that outbound sequence number and before sending it.

### 4.8 Simulator

`sim/acceptor.cfg.template`; `run.py` fills in the braces:

```
[DEFAULT]
ConnectionType=acceptor
SocketReuseAddress=Y
SocketNodelay=Y
StartTime={now_utc_minus_2h}
EndTime={now_utc_minus_2h_minus_1s}
FileStorePath={run_dir}/exch/store
FileLogPath={run_dir}/exch/log
UseDataDictionary=Y
DataDictionary={repo}/third_party/FIX44.xml
PersistMessages=Y
ResetOnLogon=N
ResetOnLogout=N
ResetOnDisconnect=N
RefreshOnLogon=N

[SESSION]
BeginString=FIX.4.4
SenderCompID=EXCH
TargetCompID=GW
SocketAcceptPort=9880
```

- **Session times:** do not use `00:00:00` to `00:00:00`. (probe) QuickFIX then logs the session out at midnight UTC and resets. The rendered times put the daily boundary about 22 hours after the run starts.
- `NonStopSession` does not exist in the packaged 1.15.1 headers. Do not use it.
- Build with `CXX_STANDARD 14`. Override methods need the same `throw(...)` lists as the QuickFIX headers.
- ExecID and OrderID must be unique across simulator restarts (prefix them with the start time).

| Input | Behaviour |
| --- | --- |
| Symbol `BAD` | ExecutionReport 150=8, Text `unknown symbol` |
| Quantity <= 100 | New, then a full fill |
| Quantity > 100 | New; the order rests |
| Cancel of a resting order | Canceled |
| Cancel of an unknown order | OrderCancelReject, 102=1 |
| Symbol `RACEP`, quantity > 100, then cancel | Fill 100, then Canceled |
| Symbol `RACEF`, quantity > 100, then cancel | Full fill, then OrderCancelReject, 102=0 |

The last two exist only to test fills during a pending cancel.

## 5. Market data contracts

### 5.1 Input files

Nasdaq day files are [BinaryFILE](https://nasdaqtrader.com/content/technicalSupport/specifications/dataproducts/binaryfile.pdf): each message is a **2 byte big-endian length** followed by that many bytes. The length does not count itself. A zero length marks the end of the session; if it is missing, treat the file as ending at EOF and warn. Our own slices and fixtures use the same format and always end with the zero length.

Default day file: [`12302019.NASDAQ_ITCH50.gz`](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/12302019.NASDAQ_ITCH50.gz). On 30 December 2026 the [directory listing](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/) showed it at **3,524,013,057 bytes** (about 3.5 GB compressed). The file itself was not downloaded while writing this.

### 5.2 Slicer

`slice_itch.py` streams the gzip file and never unpacks it to disk. It keeps:

- every `S` (System Event, locate 0);
- `R` (Stock Directory) and `H` (Trading Action) for the chosen symbols, learning their locate codes from `R`;
- `A F E C X D U` whose Stock Locate (bytes 1 to 2 of every message) is a chosen one.

It drops everything else and stops at the first message whose timestamp (6 bytes at offset 5, nanoseconds since midnight) is 10:00:00 or later. It starts at the beginning of the file, so no resting order is missing. It prints a count per type and fails if a chosen symbol has no `R`.

### 5.3 Message types

All integers are big-endian and unsigned. Price(4) has 4 implied decimals. Offsets and lengths are from the ITCH 5.0 spec.

| Type | Meaning | Bytes | Fields used (offset:size) | Book effect |
| --- | --- | --- | --- | --- |
| S | System event | 12 | event 11:1 | None |
| R | Stock directory | 39 | stock 11:8 | Map locate to symbol |
| H | Trading action | 25 | stock 11:8, state 19:1 | None |
| A | Add order | 36 | ref 11:8, side 19:1, shares 20:4, stock 24:8, price 32:4 | Add |
| F | Add order with MPID | 40 | as A | Add |
| E | Executed | 31 | ref 11:8, shares 19:4 | Reduce |
| C | Executed with price | 36 | ref 11:8, shares 19:4, price 32:4 | Reduce at the **order's** price |
| X | Partial cancel | 23 | ref 11:8, shares 19:4 | Reduce |
| D | Delete | 19 | ref 11:8 | Remove |
| U | Replace | 35 | old ref 11:8, new ref 19:8, shares 27:4, price 31:4 | Remove old, add new with same side and symbol |

Skip any other type by its length, but it still consumes a sequence number.

### 5.4 MoldUDP64 and replay

| Packet part | Size | Content |
| --- | --- | --- |
| Session | 10 | ASCII |
| Sequence number | 8 | Sequence of the first message; for heartbeat and end of session, the next expected |
| Message count | 2 | 0 heartbeat, 0xFFFF end of session |
| Blocks | | per message: 2 byte length, then the message |

A request packet has the same 20 bytes: session, first sequence wanted, number of messages wanted. The server replies by unicast to the requesting socket with a normal packet. It may return only what fits in one packet, so the listener asks again for the rest.

`replay.py`:

- Sequence numbers start at **1**. The adaptor expects 1, so losing the first packet is detected.
- UDP payload, header included, is at most **1400 bytes**. `--max-msgs-per-packet` (0 = no limit) applies to first sends and retransmissions.
- Paces at `--pps` packets per second (default 2000).
- Sends a heartbeat after 1 s without data.
- After the data, sends end of session once a second for `--linger` seconds and keeps answering requests; each request restarts the linger.
- Waits for the adaptor's `feed_ready` event before sending the first packet.
- Serves requests from memory.

**Receive buffer.** The adaptor asks for `SO_RCVBUF` 4 MiB and logs what `getsockopt` returns, because Linux silently caps the request at `net.core.rmem_max`. It enables `SO_RXQ_OVFL` and reports kernel drops as `rx_dropped`. (probe) On a 6.18 kernel, an effective buffer of 425,984 bytes, which is what `rmem_max=212992` allows, held 184 datagrams of 1400 bytes with nobody reading. Measure again on your machine.

The fixture is 9 packets, so F0 cannot overflow the buffer even if the adaptor stalls. For real slices UDP gives no guarantee: assert `rx_dropped == 0` on a clean run, and lower `--pps` if it is not.

Use UDP unicast. Multicast is an optional extra in M10.

### 5.5 Recovery

States: `LIVE`, `WAITING`, `STALE`, `BROKEN`.

| From | Event | Action | To |
| --- | --- | --- | --- |
| `LIVE` | A packet, heartbeat or end of session shows a sequence above `next_seq` | Buffer any data; start the reorder timer | `WAITING` |
| `WAITING` | The hole fills within `reorder_wait_ms` (50) | Apply in order; event `feed_reorder_healed`; no request | `LIVE` |
| `WAITING` | Timer expires | Event `feed_gap`; request from `next_seq` up to the first buffered message | `STALE` |
| `STALE` | `next_seq` advances but holes remain | Reset the request count; request the rest at once | `STALE` |
| `STALE` | No advance for `retry_ms` (200) | Request again, at most `max_requests` (5) in total without advance | `STALE` |
| `STALE` | Buffer drained | Event `feed_recovered` | `LIVE` |
| `STALE` | Requests used up, or buffer over 100,000 messages or 16 MiB | Event `feed_broken` | `BROKEN` |

- Apply messages strictly in order. Ignore messages below `next_seq` or already buffered, and count packets that were entirely duplicates.
- Request at most 65534 messages (0xFFFF has another meaning).
- In `BROKEN`, stop applying. Books stay as of `next_seq - 1` and **all of them are suspect**, because nobody knows which symbols the lost messages named. Keep receiving and counting. Snapshot recovery is out of scope.

### 5.6 Book and validation

Hash map from order reference to order; two sorted price maps per symbol; top of book as output. An execution or cancel larger than the remaining shares is clamped and logged as `book_error`. An unknown reference increments `unknown_refs`.

Verify four ways: hand-written byte fixtures for every type; `ref_book.py` (a short independent Python book) giving identical snapshots every 1,000 messages; `unknown_refs == 0` and no `book_error` on a clean run; faulted and recovered output identical to clean output.

`book.csv`, written through a temporary file and rename:

```
symbol,bid_px,bid_qty,ask_px,ask_qty,state,last_seq
AAA,10.0200,100,10.0500,150,LIVE,18
BBB,20.0500,10,20.0800,500,LIVE,18
```

An empty side has empty fields. `snapshots.csv` has `seq,symbol,bid_px,bid_qty,ask_px,ask_qty`, one row per symbol every 1,000 messages and at the end.

### 5.7 Scenario fixture

`make_fixture.py` writes exactly these 18 messages. Symbols: `AAA` locate 1, `BBB` locate 2. Timestamps start at 09:30:00 and step by 1 ms. MPID in `F` is `TEST`.

| Seq | Message | Seq | Message |
| --- | --- | --- | --- |
| 1 | S `O` | 10 | E ref 5, 20 |
| 2 | R AAA | 11 | C ref 2, 50 at 10.0400 |
| 3 | R BBB | 12 | X ref 3, 100 |
| 4 | A AAA ref 1 B 100 @ 10.0000 | 13 | D ref 4 |
| 5 | A AAA ref 2 S 200 @ 10.0500 | 14 | A BBB ref 6 S 500 @ 20.0800 |
| 6 | A BBB ref 3 B 300 @ 20.0000 | 15 | U ref 1 to ref 7, 120 @ 10.0200 |
| 7 | F BBB ref 4 S 400 @ 20.1000 | 16 | S `Q` |
| 8 | S `S` | 17 | E ref 7, 20 |
| 9 | A AAA ref 5 B 50 @ 10.0100 | 18 | A BBB ref 8 B 10 @ 20.0500 |

Expected books (computed with a throwaway Python book):

| After | AAA bid, ask | BBB bid, ask |
| --- | --- | --- |
| 18 messages | 100 @ 10.0200, 150 @ 10.0500 | 10 @ 20.0500, 500 @ 20.0800 |
| 6 messages | 100 @ 10.0000, 200 @ 10.0500 | 300 @ 20.0000, none |

With `--max-msgs-per-packet 2`, packet *k* (1 to 9) carries messages 2k-1 and 2k.

## 6. Fault injection files

`faultproxy.py` parses whole FIX frames. Each fault fires **once**. `faults.json`:

```json
{"faults": [{"id": "f1", "direction": "exch_to_gw",
             "match": {"msg_type": "8", "nth": 1}, "action": "drop"}]}
```

`match` may use `msg_type`, `seq`, `poss_dup` (true or false) and `nth` (1-based among matches). `direction` is `gw_to_exch` or `exch_to_gw`.

| Action | Effect |
| --- | --- |
| `drop` | Remove that message |
| `corrupt_checksum` | Add 1 (mod 256) to tag 10 |
| `delay_ms` (with `"ms"`) | Hold this and every later message in that direction, keeping order |
| `blackhole` | Discard this and everything later in that direction, on this connection only |

When either side closes, the proxy closes the other. The next connection is forwarded normally.

`faultproxy.jsonl` example:

```json
{"ts":"2026-12-30T10:11:12.345678Z","mono_ns":8123456789,"fault_id":"f1","action":"drop","direction":"exch_to_gw","msg_type":"8","seq":2,"len":171}
```

Feed faults use 1-based **data packet** numbers, first transmissions only. Actions: `drop`, `duplicate` (send twice back to back), `swap_with_next` (send packet n+1 then n, with no pacing pause between).

```json
{"faults": [{"id": "f1", "packet": 4, "action": "drop"}]}
```

`replay.jsonl` example (retransmissions and ignored requests are logged too):

```json
{"ts":"2026-12-30T10:20:00.000100Z","mono_ns":9000000000,"fault_id":"f1","action":"drop","packet":4,"seq_first":7,"count":2}
```

## 7. Log and output schemas

### 7.1 wire.log

One line per valid frame, sent or received, retransmissions included, in the layout QuickFIX's FileLog uses:

```
20261230-10:11:12.123456000 : 8=FIX.4.4␁9=61␁35=A␁34=1␁49=GW␁...␁10=208␁
```

`␁` stands for the raw 0x01 byte. There is **no direction marker**. `doctor` gets direction from tag 49: equal to the gateway's CompID means outbound, otherwise inbound. This also works on the simulator's log, given to `doctor` as `--peer-log`.

### 7.2 events.jsonl

Common fields: `ts` (UTC, microseconds), `mono_ns`, `component` (`gateway` or `feed`), `event`.

| Event | Extra fields |
| --- | --- |
| `process_start` | gateway: `sender`, `target`, `heartbtint`, `stale_after_s` |
| `journal_created`, `journal_restored`, `journal_truncated` | `records`, `next_out`, `next_in` |
| `state_change` | `from`, `to`, `reason` |
| `garbled` | `reason` (`checksum`, `body_length`, `header`), `declared`, `computed`, `len`, `hex` (first 256 bytes) |
| `resend_requested` | `begin`, `seen`, `attempt` |
| `resend_received` | `begin`, `end`, `last_sent` |
| `resend_answered` | `replayed` (seqs), `gapfilled` (`[from,to]` pairs) |
| `recovery_complete` | `begin`, `end` |
| `order_state` | `cl_ord_id`, `from`, `to`, `exec_id` |
| `order_not_delivered`, `cancel_not_delivered` | `cl_ord_id`, `seq`, `age_ms`, `limit_ms` |
| `resend_skipped_acknowledged` | `cl_ord_id`, `seq` |
| `unexpected_execution`, `order_state_disputed`, `unknown_order` | `cl_ord_id`, `detail` |
| `heartbeat_timeout` | `silent_ms` |
| `logon_refused` | `text` |
| `action_needed` | `reason`, `detail` |
| `feed_ready` | `rcvbuf_effective` |
| `feed_reorder_healed` | `seq_first`, `seq_last` |
| `feed_gap` | `seq_first`, `seq_last` |
| `feed_duplicate` | `seq_first`, `count` |
| `feed_recovered` | `seq_first`, `seq_last`, `ms`, `types` (count per type), `symbols` |
| `feed_broken` | `seq_first`, `seq_last`, `requests`, `reason` |
| `book_error` | `seq`, `ref`, `detail` |

Garbled bytes go **only** here, as hex, never into wire.log. They are always inbound.

```json
{"ts":"2026-12-30T10:11:12.400000Z","mono_ns":8200000000,"component":"gateway","event":"garbled","reason":"checksum","declared":"124","computed":"123","len":171,"hex":"383d4649582e342e34..."}
```

### 7.3 status.json

Rewritten each second and on state change, through a temporary file and rename.

```json
{"ts":"2026-12-30T10:11:13.000000Z","component":"gateway","state":"Active","next_out":4,"next_in":4,
 "orders":[{"cl_ord_id":"G20261230T101112123-1","symbol":"ACME","side":"BUY","qty":50,"price":"10.0000",
            "state":"FILLED","cum_qty":50,"leaves_qty":0}],
 "last_error":null}
```

```json
{"ts":"2026-12-30T10:20:01.000000Z","component":"feed","state":"LIVE","session":"KIT0000001","next_seq":19,
 "buffered":0,"requests_sent":2,"duplicate_packets":0,"reorders_healed":0,"unknown_refs":0,
 "rx_dropped":0,"rcvbuf_effective":425984}
```

## 8. doctor

Python standard library. Reads `gw/` and `feed/` (whichever exist) and, optionally, `--peer-log`.

### 8.1 Findings

Severity: `info`, `warn` (seen and resolved, or a final business answer), `action` (a person must do something). **Exit code is the highest severity present:** none or info 0, warn 1, action 2. So a run with a slow response and an undelivered order exits 2. All findings are still listed, `action` first.

Confidence describes the **cause**, not the symptom: `confirmed` (the logs given prove it), `likely` (consistent, another explanation possible), `unknown` (the symptom is certain, the logs cannot say why).

| Code | Severity | Evidence | Cause, confidence (one side → with `--peer-log`) | Next step |
| --- | --- | --- | --- | --- |
| `FIX_GAP` inbound | warn | Our ResendRequest, then replay or gap fill | `not_received` unknown → `sent_but_not_received` confirmed | None if complete |
| `FIX_GAP` inbound after a garbled message | warn | As above plus `garbled` | `follows_garbled_message` likely → `garbled_in_transit` confirmed | None if complete |
| `FIX_GAP` outbound | warn | Peer's ResendRequest | `sent_but_not_received` likely → confirmed | None if complete |
| `ORDER_NOT_DELIVERED` | action | `order_not_delivered` | `not_resent_stale` confirmed | Confirm with the exchange that it is not live and with the trader that it is still wanted, then enter a new order |
| `CANCEL_NOT_DELIVERED` | action | `cancel_not_delivered` | `not_resent_stale` confirmed | The original order is still live. Cancel again |
| `ORDER_UNANSWERED` | action | Sent, no report, and older than 5 s at the last log line | `no_execution_report` unknown → unchanged | Ask the exchange before resending |
| `GARBLED` | warn | `garbled` | `checksum_mismatch` or `length_mismatch`, confirmed | Check network path or peer encoder |
| `SEQ_TOO_LOW` | action | `logon_refused` or Logout text | `local_journal_lost` likely if `journal_created` follows earlier traffic, else `local_sequence_behind_peer` unknown | Agree a sequence number or reset with the counterparty |
| `HEARTBEAT_TIMEOUT` | warn if the session came back, else action | `heartbeat_timeout` | `no_inbound_traffic` unknown → `sent_by_peer_not_received` confirmed | Check connectivity and peer process |
| `RECOVERY_FAILED` | action | `action_needed` `recovery_failed` | `resend_not_completed` confirmed | Ask the counterparty to check its resend |
| `REJECT` | warn | 35=3, 35=9, 35=j, or 150=8 | `rejected_by_exchange` confirmed; put Text in `details` | Read the reason |
| `SLOW_RESPONSE` | warn | New order to first report over 100 ms | `response_over_threshold` unknown → `delayed_in_transit` confirmed | Compare both sides' timestamps |
| `UNEXPECTED_EXECUTION`, `ORDER_STATE_DISPUTED` | action | event | `state_disagrees_with_exchange` confirmed | Reconcile with the exchange |
| `FEED_SEQUENCING` | info | `feed_duplicate`, `feed_reorder_healed` | `duplicate_or_reordered_packets` confirmed | None |
| `FEED_GAP` | warn | `feed_gap`, `feed_recovered` | `not_received` unknown; `dropped_in_receive_buffer` likely if `rx_dropped` > 0 | None |
| `FEED_UNRECOVERED` | action | `feed_broken` | `rerequest_unanswered` confirmed | Restart the feed; treat every book as wrong |

Rules that keep the output exact:

- One gap finding per recovery episode. A refused logon produces `SEQ_TOO_LOW` only, no gap finding.
- One-sided, an outbound gap covers what was asked for (`begin` to the last message sent). With `--peer-log`, narrow it to sequences the peer never received as originals.
- Inbound, the range is `begin` to `seen - 1`; with `--peer-log`, every sequence the peer sent that we did not receive.
- `orders` lists the orders whose messages are in the range.
- No `SLOW_RESPONSE` for an order whose first report was a retransmission or that was inside a gap episode.
- No `ORDER_UNANSWERED` for an order already reported as not delivered.
- Deduplicate execution reports by ExecID.
- "Older than 5 s" is measured against the last log line, not the current clock, so output is repeatable.
- On one machine the clocks match. In production, comparing two sides needs synchronised clocks; the README must say so.

### 8.2 --json

```json
{"version": 1, "run_dir": "runs/20261230T101100-F03", "peer_log": null, "exit_code": 2,
 "findings": [
  {"code": "ORDER_NOT_DELIVERED", "severity": "action", "cause": "not_resent_stale",
   "confidence": "confirmed", "direction": "GW->EXCH", "seq_first": 2, "seq_last": 2,
   "orders": ["G20261230T101112123-1"], "evidence": ["gw/wire.log:4", "gw/events.jsonl:11"],
   "next_step": "Confirm with exchange and trader before entering a new order",
   "details": {"age_ms": 3010, "limit_ms": 2000}}
 ],
 "stats": {"wire_lines": 8, "events": 19}}
```

The other findings of that run are omitted from the example. `direction` is `GW->EXCH`, `EXCH->GW`, `FEED->ADAPTOR` or null. For feed findings, `details` has `types` and `symbols` (sorted), and `duplicate_packets` and `reorders_healed` for `FEED_SEQUENCING`.

Text output:

```
[ACTION] Order G20261230T101112123-1 NOT DELIVERED (GW->EXCH, seq 2)
  cause: confirmed - not resent; 3.0 s old, limit 2.0 s
  evidence: gw/wire.log:4, gw/events.jsonl:11
  next: confirm with exchange and trader, then enter a new order
```

## 9. Milestones

`faultproxy.py` supports `"times": N` (default 1) on a fault, to let it fire N times in integration tests.

Every milestone ends with rule 4. From M1 on, all earlier tests must still pass: `ctest --test-dir build --output-on-failure` and `python3 scenarios/run.py` (once it exists).

### M0. Toolchain, simulator and claim tests

**Create:** `install.sh`, `CMakeLists.txt`, `sim/`, `third_party/`, `tests/probes/probe_quickfix.py`, `.gitignore`, `README.md` (stub).

**Tasks**

1. Write `install.sh`:

```bash
#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
SUDO=""
if [ "$(id -u)" -ne 0 ]; then
  command -v sudo >/dev/null || { echo "Run as root or install sudo" >&2; exit 1; }
  SUDO="sudo"
fi
$SUDO apt-get update
$SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
  build-essential cmake libquickfix-dev libgtest-dev python3 clang libclang-rt-18-dev \
  ca-certificates
cmake -S . -B build
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

`libclang-rt-18-dev` is listed because, without recommended packages, `clang` alone cannot link libFuzzer (probe).

2. Build the simulator (4.8) and register the probe script as a CTest test named `probe_quickfix`.
3. The probe speaks raw FIX from Python, waits for the Logon reply before sending anything else, and turns each claim below into a test. None of them is a fact until it passes.

| Test | Claim |
| --- | --- |
| P1 | A missing message produces ResendRequest with 7 = the hole and 16 = 0 |
| P2 | A replayed order with a gap fill after it is accepted and gets an execution report |
| P3 | QuickFIX replays its own reports with 43=Y and 122, and gap fills its Logon |
| P4 | A bad checksum gets no reply; the next good message gets a ResendRequest |
| P5 | A too-low sequence gets `Logout` with `MsgSeqNum too low, expecting X but received Y`, then disconnect |
| P6 | Compiling `<quickfix/Session.h>` with `-std=c++17` fails on dynamic exception specifications; with `-std=c++14` it works |
| P7 | `dpkg -L libquickfix-dev` lists no `FIX44.xml` |
| P8 | Lose order O1, send O2. One SequenceReset over both: O2 is not executed. Two separate ones: O2 **is** executed |
| P9 | QuickFIX does not repeat an unanswered ResendRequest (observe 3 s, then send a heartbeat) |
| P10 | SequenceReset lowering the expected number gets a Reject |

**Prove it:** `./install.sh`, then `python3 tests/probes/probe_quickfix.py`

**Expected:** ten lines `P1 PASS` to `P10 PASS`, then `10 passed, 0 failed`. If one fails, stop and report; the design depends on it.

**Not yet:** any gateway, feed or doctor code.

### M1. FIX codec

**Create:** `gateway/fix_codec.{hpp,cpp}`, `tests/unit/test_codec.cpp`.

**Tasks:** section 4.1, encoding, and re-encoding for retransmission. Add `-DKIT_SANITIZE=ON` (AddressSanitizer and UBSan on our C++17 targets). Test: a message split at every byte boundary; two messages in one read; bad checksum; BodyLength too short; too long with a good message following; wrong third tag; frame over 64 KiB; resynchronisation; retransmission fields.

**Prove it:**

```
cmake --build build -j && ctest --test-dir build -R unit_codec --output-on-failure
cmake -S . -B build-asan -DKIT_SANITIZE=ON && cmake --build build-asan -j && ctest --test-dir build-asan -R unit_codec --output-on-failure
```

**Expected:** `100% tests passed` twice, with no sanitizer report.

**Not yet:** sockets, session states.

### M2. Session, socket, logs, and the test harness

**Create:** `gateway/session`, `gateway/main`, `tools/gwctl.py` (`status`, `logout`, `logon`, `stop`), `tools/faultproxy.py` (pass-through and injection log), `tools/doctor.py` (log readers and output, no rules), `scenarios/run.py` (runner and matcher), `config/gateway.conf`, `tests/unit/test_session.cpp`, `tests/integration/test_session.py`.

**Tasks:** Logon, Heartbeat, TestRequest, Logout, too-low and logon-refused rows of 4.3; all timers; wire.log, events.jsonl, status.json. Gap rows come in M4: until then a higher sequence goes to `Halted` with `action_needed`. Unit-test each implemented row and timer with a fake clock. Keep sequence numbers in memory.

**Prove it:** `ctest --test-dir build --output-on-failure && python3 tests/integration/test_session.py`

**Expected:** `100% tests passed`; integration test prints `logon PASS`, `heartbeat PASS`, `testrequest PASS`, `logout PASS`, and `4 passed, 0 failed`.

**Not yet:** orders, journal, resend.

### M3. Orders and journal, with F00, F07, F08

**Create:** `gateway/journal`, `gateway/orders`, `tests/unit/test_journal.cpp`, `test_orders.cpp`, `tests/integration/test_race.py`, `scenarios/F00.json`, `F07.json`, `F08.json`.

**Tasks:** 4.5, 4.7 (restore included), `gwctl new` and `cancel`, `delay_ms` in the proxy, doctor rules `REJECT`, `SLOW_RESPONSE`, `ORDER_UNANSWERED`, `UNEXPECTED_EXECUTION`, `ORDER_STATE_DISPUTED`. Unit-test every row of the order table. Journal tests: round trip, truncation at every byte of the last record, bad CRC in the middle. Race test: `RACEP` ends `CANCELED` with 100 filled; `RACEF` ends `FILLED`. Add a smoke order to `install.sh` by running `python3 scenarios/run.py F00`.

**Prove it:** `ctest --test-dir build --output-on-failure && python3 tests/integration/test_race.py && python3 scenarios/run.py F00 F07 F08`

**Expected:**

```
F00 PASS exit=0
F07 PASS exit=1
F08 PASS exit=1
passed 3/3
```

**Not yet:** resend, gap handling, stale orders, market data.

### M4. Gap recovery, with F01, F02, F04, F06

**Create:** `scenarios/F01.json`, `F02.json`, `F04.json`, `F06.json`, `tests/integration/test_resend.py`.

**Tasks:** all of 4.3 and 4.4 except staleness; `drop`, `corrupt_checksum`, `blackhole` in the proxy; doctor rules `FIX_GAP`, `GARBLED`, `HEARTBEAT_TIMEOUT`, `RECOVERY_FAILED`, and `--peer-log`. Integration tests with `resend_timeout_s=1`: (a) F01's fault plus a fault that drops the first two retransmitted reports: the second request succeeds; (b) the same with `times: 6`: three attempts, then `Halted` and `RECOVERY_FAILED`.

**Prove it:** `ctest --test-dir build --output-on-failure && python3 tests/integration/test_resend.py && python3 scenarios/run.py F00 F01 F02 F04 F06 F07 F08`

**Expected:** `retry PASS`, `give_up PASS`, then `passed 7/7`.

**Not yet:** stale orders, restart scenarios, market data.

### M5. Stale orders and restart, with F03, F05

**Create:** `scenarios/F03.json`, `F05.json`, `tests/integration/test_restart.py`, `test_stale.py`.

**Tasks:** staleness, cancel expiry (4.6), single-SequenceReset merging, `--reset-seq`, crash hook. Doctor rules `ORDER_NOT_DELIVERED`, `CANCEL_NOT_DELIVERED`, `SEQ_TOO_LOW`. Tests:

- `crash_after_journal`: `GW_CRASH_AFTER_JOURNAL=2`, send one order, restart. The exchange asks for it, the gateway replays it, exactly one fill.
- `stale_cancel`: rest an order, `cancel_stale_after_s=2`, drop the cancel, wait 3 s, send another order. Order stays `NEW`, `CANCEL_NOT_DELIVERED`.
- `cancel_replayed`: same with the default 0. Order ends `CANCELED`.
- `split_gapfill`: stale order with heartbeats around it: wire.log shows one SequenceReset.
- `acked_not_replayed`: a ResendRequest from sequence 1 after a filled order: gap filled, state unchanged.
- `reset_seq`: both sides restart at 1.

**Prove it:** `ctest --test-dir build --output-on-failure && python3 tests/integration/test_restart.py && python3 tests/integration/test_stale.py && python3 scenarios/run.py`

**Expected:** every named test `PASS`; `passed 9/9`.

**Not yet:** market data.

### M6. Minimum version

**Create:** `tests/fuzz/fuzz_fix.cpp`, `.github/workflows/ci.yml`, `README.md`, `docs/scorecard.md`.

**Tasks:** libFuzzer target for the codec (`-DKIT_FUZZ=ON`, clang, builds only fuzz targets); CI on `ubuntu-24.04` running `install.sh` and all scenarios; README with the problem, scorecard, one-command install, design choices and out-of-scope list; run each scenario 20 times and record the real table; then the held-out process (section 11).

**Prove it:**

```
./install.sh && ./install.sh
cmake -S . -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DKIT_FUZZ=ON && cmake --build build-fuzz -j && ./build-fuzz/fuzz_fix -max_total_time=60
python3 scenarios/run.py --repeat 20
docker run --rm -v "$PWD":/src:ro ubuntu:24.04 bash -c 'cp -r /src /tmp/kit && rm -rf /tmp/kit/build* && /tmp/kit/install.sh'
```

**Expected:** both installs end with `passed 9/9` (the second changes no packages); the fuzzer exits 0; the repeat prints `F00 20/20` to `F08 20/20`; the container run ends with `passed 9/9`. Any lower count is a bug to fix, and the README reports what was measured. If Docker is unavailable, say the fresh-container check was **not run**.

**Not yet:** market data, status page, benchmarks.

### M7. Slicer, fixture, replayer, reference book

**Create:** `tools/slice_itch.py`, `make_fixture.py`, `ref_book.py`, `replay.py`, `tests/integration/test_feed_tools.py`, `tests/fixtures/fixture.itch`.

**Tasks:** 5.1 to 5.4, 5.7, feed faults. Confirm the packet layout against the Nasdaq MoldUDP64 PDF and record it in the notes. Tests: framing round trip; slicer on a small synthetic gzip (filtering and time cut); packet bytes; a request answered partially; each fault.

**Prove it:**

```
python3 tools/make_fixture.py --out tests/fixtures/fixture.itch
python3 tools/ref_book.py --input tests/fixtures/fixture.itch --out /tmp/ref.csv --snapshots /tmp/snap.csv && cat /tmp/ref.csv
python3 tests/integration/test_feed_tools.py
```

**Expected:** the two rows for 18 messages in 5.6, with `LIVE,18`; every test `PASS`.

**Manual, on your machine:** download the day file, check its size is 3524013057 bytes, run the slicer, and record counts per type. The directory also lists a 72 byte `.md5sum` file; use it if it downloads, and say so if it does not.

**Not yet:** C++ feed code.

### M8. Adaptor and book, with the feed part of F00

**Create:** `feed/mold`, `itch`, `book`, `main`, `tests/unit/test_itch.cpp`, `test_book.cpp`, `tests/fuzz/fuzz_mold.cpp`.

**Tasks:** 5.3, 5.6, feed status and events. Until M9 any hole goes straight to `BROKEN`.

**Prove it:** `ctest --test-dir build --output-on-failure && python3 scenarios/run.py F00`

**Expected:** `F00 PASS exit=0`, covering both halves: final books equal 5.6, `rx_dropped` 0, `unknown_refs` 0.

**Manual:** run a real slice; `snapshots.csv` must equal `ref_book.py`'s, with `unknown_refs` and `rx_dropped` 0.

**Not yet:** reorder wait, re-request.

### M9. Feed recovery, with F09, F10, F11

**Create:** `feed/recovery`, `tests/unit/test_recovery.cpp`, `test_recovery_property.cpp`, `scenarios/F09.json` to `F11.json`.

**Tasks:** 5.5 and doctor's `FEED_*` rules. Unit-test every row. The property test runs the C++ recovery and book over 1,000 fixed seeds of loss, duplication and reordering, including lost replies: whenever it ends `LIVE`, books equal the reference; with a bounded number of lost replies it must end `LIVE`; and a control run with recovery off **must** show mismatches, which proves the test can fail. This replaces the old plan's simulation claim.

**Prove it:** `ctest --test-dir build --output-on-failure && python3 scenarios/run.py`

**Expected:** `100% tests passed`; `passed 12/12`.

**Not yet:** status page, benchmarks, multicast.

### M10. Status page, benchmarks, demo

**Create:** `tools/status.py`, `bench/`, README updates.

**Tasks:** standard library HTTP server on 127.0.0.1, one auto-refreshing page with session state, sequence numbers, feed state, top of book and findings; escape all values; no buttons. Benchmarks: FIX parse time per message on a fixed set; order to execution report p50 and p99 over 10,000 paced orders after warm-up; feed decode and book update rate from memory. Report CPU model, kernel, compiler and flags. The round trip includes QuickFIX and the kernel; say so, and do not call it low latency trading performance. Video, 3 minutes: send one order; F03 and doctor's explanation; F09 showing `STALE` then recovery; the scorecard.

**Prove it:** `python3 tools/status.py --run-dir <a kept run> --port 8000` then `curl -s 127.0.0.1:8000`; run the benchmark targets; `python3 scenarios/run.py --repeat 20`.

**Expected:** HTML containing the session and feed state; three measurements from your machine; a `20/20` line per scenario or an honest lower count.

**Cut first if short of time:** multicast, fuzzing the feed, extra benchmarks, page styling. Never cut the scenario runner.

## 10. Scenarios

### 10.1 File format

```json
{"name": "F02",
 "gateway": {"heartbtint": 30, "stale_after_s": 10},
 "faults": [{"id": "f1", "direction": "gw_to_exch", "match": {"msg_type": "D", "nth": 1}, "action": "drop"}],
 "steps": [["wait_state", "Active"],
           ["new", "ACME", "BUY", 50, "10.0000"],
           ["new", "ACME", "BUY", 50, "10.0000"],
           ["wait_order", "O2", "FILLED"],
           ["stop"]],
 "expect": {"exit_code": 1, "orders": {"O1": "FILLED", "O2": "FILLED"},
   "findings": [{"code": "FIX_GAP", "severity": "warn", "cause": "sent_but_not_received", "confidence": "likely",
                 "direction": "GW->EXCH", "seq_first": 2, "seq_last": 3, "orders": ["O1", "O2"]}],
   "findings_with_peer_log": [{"code": "FIX_GAP", "severity": "warn", "cause": "sent_but_not_received",
                 "confidence": "confirmed", "direction": "GW->EXCH", "seq_first": 2, "seq_last": 2, "orders": ["O1"]}]}}
```

The runner names orders `O1`, `O2` in command order and replaces real ClOrdIDs with these names before comparing. Steps also include `wait_event`, `cancel`, `sleep_s`, `kill`, `delete` and `start`. Every `wait` has a 10 s timeout and failing it fails the scenario.

A scenario passes only if: every fault appears in the injection record; the findings match exactly, with none missing and none extra, both without and with `--peer-log`; `doctor`'s exit code matches; and the final state matches. Compare only the fields written in the expected finding. Feed scenarios have no peer log.

### 10.2 Expected output

Heartbeat is 30 s and `stale_after_s` 10 unless stated, so short runs have no heartbeats and sequence numbers are fixed. Orders are `ACME BUY 50 10.0000` unless stated. Each finding is written `CODE severity, cause / confidence, direction, sequences, orders`.

**F00, clean run.** Inject nothing. Fault direction: none.

- FIX: O1 (qty 50) fills; O2 (qty 500) rests; cancel O2.
- Feed (from M8): replay the fixture.
- Findings: **none**. Exit **0**. Final: O1 `FILLED`, O2 `CANCELED`; feed `LIVE`, `next_seq` 19, books as after 18 messages, `requests_sent` 0, `rx_dropped` 0, `unknown_refs` 0.

**F01, lost execution report.** Drop the first `8`. Direction: **EXCH->GW**.

- `FIX_GAP warn, not_received / unknown, EXCH->GW, 2..2, [O1]`
- With peer log: `sent_but_not_received / confirmed`, 2..2.
- Exit **1**. O1 `FILLED`, applied once.

**F02, lost order.** Drop the first `D`; send O2 at once. Direction: **GW->EXCH**.

- `FIX_GAP warn, sent_but_not_received / likely, GW->EXCH, 2..3, [O1, O2]`
- With peer log: `confirmed`, 2..2, [O1].
- Exit **1**. O1 and O2 `FILLED`, each once.

**F03, lost order goes stale.** `stale_after_s` 2. Drop the first `D`, wait 3 s, send O2. Direction: **GW->EXCH**.

- `ORDER_NOT_DELIVERED action, not_resent_stale / confirmed, GW->EXCH, 2..2, [O1]`
- `FIX_GAP warn, sent_but_not_received / likely, GW->EXCH, 2..3, [O1, O2]`
- With peer log: the gap becomes `confirmed`, 2..2, [O1]; the other is unchanged.
- Exit **2**. O1 `NOT_DELIVERED`, O2 `FILLED`. The exchange has no report for O1.

**F04, corrupted message.** `corrupt_checksum` on the first `8`. Direction: **EXCH->GW**.

- `GARBLED warn, checksum_mismatch / confirmed, EXCH->GW`
- `FIX_GAP warn, follows_garbled_message / likely, EXCH->GW, 2..2, [O1]`
- With peer log: the gap becomes `garbled_in_transit / confirmed`.
- Exit **1**. O1 `FILLED`.

**F05, journal lost.** O1 fills; `kill -9` the gateway; delete `journal.bin`; start it again. Direction: **GW->EXCH** (the gateway's numbers are behind).

- `SEQ_TOO_LOW action, local_journal_lost / likely, GW->EXCH`; `details.text` is `MsgSeqNum too low, expecting 3 but received 1`
- With peer log: the same.
- Exit **2**. Gateway `Halted`, does not reconnect, no orders in status.json.

**F06, silent exchange.** `heartbtint` 2. `blackhole` from the exchange's message with `seq` 2. Direction: **EXCH->GW**. Wait for `heartbeat_timeout`, then `recovery_complete`.

- `HEARTBEAT_TIMEOUT warn, no_inbound_traffic / unknown, EXCH->GW`
- `FIX_GAP warn, not_received / unknown, EXCH->GW`, `seq_first` 2, orders [], `details.app_messages` 0. `seq_last` depends on timing and is not compared.
- With peer log: `sent_by_peer_not_received / confirmed` and `sent_but_not_received / confirmed`.
- Exit **1**. Session `Active`.

**F07, slow report.** `delay_ms` 500 on the first `8`. Direction: **EXCH->GW**.

- `SLOW_RESPONSE warn, response_over_threshold / unknown, EXCH->GW, [O1]`
- With peer log: `delayed_in_transit / confirmed`.
- Exit **1**. O1 `FILLED`.

**F08, rejected order.** O1 is `BAD BUY 50 10.0000`. No network fault; the bad input travels GW->EXCH and the reject EXCH->GW.

- `REJECT warn, rejected_by_exchange / confirmed, EXCH->GW, [O1]`; `details.text` is `unknown symbol`
- With peer log: the same.
- Exit **1**. O1 `REJECTED`.

Feed scenarios use `--max-msgs-per-packet 2`. Direction: **replay to adaptor**.

**F09, feed loss.** Drop packets 4 and 5.

- `FEED_GAP warn, not_received / unknown, FEED->ADAPTOR, 7..10`; `details.types` `{"A":1,"E":1,"F":1,"S":1}`, `symbols` `["AAA","BBB"]`
- Exit **1**. `LIVE`, books as after 18 messages, `requests_sent` 2.

**F10, unrecoverable loss.** F09 plus `--no-rerequest` (the adaptor's requests toward the server go unanswered).

- `FEED_UNRECOVERED action, rerequest_unanswered / confirmed, FEED->ADAPTOR, 7..10`, and no `FEED_GAP`
- Exit **2**. `BROKEN`, `next_seq` 7, `requests_sent` 5, adaptor exit 2, and `book.csv`:

```
AAA,10.0000,100,10.0500,200,BROKEN,6
BBB,20.0000,300,,,BROKEN,6
```

**F11, duplicates and reordering.** `duplicate` packet 3; `swap_with_next` packet 6.

- `FEED_SEQUENCING info, duplicate_or_reordered_packets / confirmed, FEED->ADAPTOR`; `duplicate_packets` 1, `reorders_healed` 1
- Exit **0**. `LIVE`, books as after 18 messages, `requests_sent` 0.

## 11. Held-out fault combinations

The rules and the F scenarios are written together, so passing them shows consistency, not diagnostic skill. To measure that:

1. The human (or a friend) writes 3 to 5 combinations in the scenario format, with expected output, and keeps them **outside the repository**. The agent never sees them.
2. Freeze the code and tag the commit.
3. The human runs `python3 scenarios/run.py --holdout-dir <dir>`.
4. Publish every result in `docs/scorecard.md`, separately from F00 to F11, failures included.
5. If a rule is changed because of a held-out result, that case becomes an ordinary scenario and a new held-out case replaces it.

## 12. Final acceptance checklist

Stage 1:

- [ ] `./install.sh` runs twice without error, and once in a fresh `ubuntu:24.04` container
- [ ] P1 to P10 pass
- [ ] Unit tests pass, also under AddressSanitizer and UBSan
- [ ] Every row of the session, resend and order tables has a test
- [ ] F00 to F08 pass 20 of 20, or the real count is published
- [ ] Held-out results are published
- [ ] `doctor.py` opens no injection or scenario file
- [ ] README lists the limits: no TLS, no fsync, no cancel before acknowledgement, a lost replay cannot be seen by the sender, clocks must match to compare two sides
- [ ] Each `docs/notes/M<n>.md` exists and you can explain it without reading it

Stage 2:

- [ ] F00 (both halves) to F11 pass
- [ ] The property test passes and its control run fails as expected
- [ ] A real slice matches the reference book with no unknown orders and no kernel drops
- [ ] Benchmarks are measured, with hardware and flags
- [ ] No Nasdaq data in git history

## Appendix: differences from the plan

| Change | Reason |
| --- | --- |
| One SequenceReset per run of skipped messages; late reports override `NOT_DELIVERED` | (probe) QuickFIX can execute a queued order that was filled over |
| Acknowledged orders are never replayed or marked undelivered | A peer that lost its state could book them twice |
| SequenceReset never lowers the expected number (the plan applied it regardless) | QuickFIX rejects it (probe); the plan would have rewound |
| A Logout with a gap asks for the gap before replying | Session layer spec 4.8.8 |
| No application messages before the Logon reply | Spec 4.3.10, and probe |
| Simulator session times are generated | `00:00:00` to `00:00:00` resets at midnight UTC (probe) |
| `doctor` tool errors exit 3 | Python's own exit codes collide with 1 and 2 |
| `gw/` and `feed/` subdirectories | Both programs write `events.jsonl` and `status.json` |
| F11 reports one `info` finding | It separates F11 from F00 without asking for action |
| Cancelling an unacknowledged order is refused | Keeps the state table small; a listed limit |
