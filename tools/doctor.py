#!/usr/bin/env python3
"""Independent FIX and feed log diagnostic tool (M2: log readers and output only)."""
import argparse
import datetime
import json
import os
import sys

SOH = b"\x01"


class Exit3Parser(argparse.ArgumentParser):
    def error(self, message):
        sys.stderr.write(f"doctor error: {message}\n")
        raise SystemExit(3)


def parse_wire_timestamp(ts_str: str):
    """Parse QuickFIX FileLog timestamp YYYYMMDD-HH:MM:SS[.frac] to UTC epoch ns."""
    main_part, dot, frac = ts_str.partition(".")
    dt = datetime.datetime.strptime(main_part, "%Y%m%d-%H:%M:%S").replace(
        tzinfo=datetime.timezone.utc
    )
    ns = 0
    if dot and frac:
        frac_padded = (frac + "000000000")[:9]
        ns = int(frac_padded)
    return int(dt.timestamp()) * 1_000_000_000 + ns


def parse_fix_fields(raw_bytes: bytes) -> dict:
    tags = {}
    for part in raw_bytes.split(SOH):
        if b"=" in part:
            k, v = part.split(b"=", 1)
            try:
                tag = int(k)
            except ValueError:
                continue
            tags[tag] = v.decode("utf-8", errors="replace")
    return tags


def read_events(path: str) -> list:
    records = []
    if not os.path.exists(path):
        return records
    with open(path, "r", encoding="utf-8") as f:
        for lineno, line in enumerate(f, start=1):
            line = line.strip()
            if not line:
                continue
            obj = json.loads(line)
            obj["_line"] = lineno
            records.append(obj)
    return records


def read_status(path: str):
    if not os.path.exists(path):
        return None
    with open(path, "r", encoding="utf-8") as f:
        return json.load(f)


def read_gateway_conf_sender(path: str):
    if not os.path.exists(path):
        return None
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            if k.strip() == "sender_comp_id":
                return v.strip()
    return None


def find_gw_sender(run_dir: str, gw_events: list) -> str:
    for ev in gw_events:
        if ev.get("event") == "process_start" and ev.get("sender"):
            return str(ev["sender"])
    conf_sender = read_gateway_conf_sender(os.path.join(run_dir, "gateway.conf"))
    if conf_sender:
        return conf_sender
    return "GW"


def read_wire_log(path: str, gw_sender: str, rel_label: str = "gw/wire.log") -> list:
    records = []
    if not os.path.exists(path):
        return records
    with open(path, "rb") as f:
        for lineno, raw_line in enumerate(f, start=1):
            raw_line = raw_line.rstrip(b"\r\n")
            if not raw_line:
                continue
            sep = raw_line.find(b" : ")
            if sep == -1:
                continue
            ts_str = raw_line[:sep].decode("ascii", errors="replace")
            frame = raw_line[sep + 3:]
            tags = parse_fix_fields(frame)
            sender = tags.get(49, "")
            direction = "GW->EXCH" if sender == gw_sender else "EXCH->GW"
            seq = 0
            try:
                seq = int(tags.get(34, "0"))
            except ValueError:
                seq = 0
            ts_ns = 0
            try:
                ts_ns = parse_wire_timestamp(ts_str)
            except ValueError:
                ts_ns = 0
            records.append({
                "line": lineno,
                "evidence": f"{rel_label}:{lineno}",
                "ts_str": ts_str,
                "ts_ns": ts_ns,
                "direction": direction,
                "msg_type": tags.get(35, ""),
                "seq": seq,
                "poss_dup": tags.get(43, "") == "Y",
                "tags": tags,
                "raw": frame,
            })
    return records


def diagnose(run_dir: str, peer_log: str = None) -> dict:
    if not os.path.isdir(run_dir):
        raise RuntimeError(f"run directory does not exist: {run_dir}")
    gw_dir = os.path.join(run_dir, "gw")
    feed_dir = os.path.join(run_dir, "feed")
    if not os.path.isdir(gw_dir) and not os.path.isdir(feed_dir):
        raise RuntimeError(f"neither gw/ nor feed/ found in {run_dir}")

    gw_events = read_events(os.path.join(gw_dir, "events.jsonl")) if os.path.isdir(gw_dir) else []
    feed_events = read_events(os.path.join(feed_dir, "events.jsonl")) if os.path.isdir(feed_dir) else []
    gw_sender = find_gw_sender(run_dir, gw_events)
    wire = read_wire_log(os.path.join(gw_dir, "wire.log"), gw_sender) if os.path.isdir(gw_dir) else []
    _gw_status = read_status(os.path.join(gw_dir, "status.json")) if os.path.isdir(gw_dir) else None
    _feed_status = read_status(os.path.join(feed_dir, "status.json")) if os.path.isdir(feed_dir) else None

    if peer_log is not None:
        if not os.path.exists(peer_log):
            raise RuntimeError(f"peer log does not exist: {peer_log}")
        _peer_wire = read_wire_log(peer_log, gw_sender, rel_label=os.path.basename(peer_log))

    # M2: log readers and output formatting only; diagnostic rules arrive in M3-M5/M9.
    findings = []
    exit_code = 0

    return {
        "version": 1,
        "run_dir": run_dir,
        "peer_log": peer_log,
        "exit_code": exit_code,
        "findings": findings,
        "stats": {
            "wire_lines": len(wire),
            "events": len(gw_events) + len(feed_events),
        },
    }


def format_text(report: dict) -> str:
    findings = report["findings"]
    if not findings:
        return (
            f"No findings (exit {report['exit_code']}; "
            f"{report['stats']['wire_lines']} wire lines, {report['stats']['events']} events)"
        )
    lines = []
    for f in findings:
        sev = f["severity"].upper()
        seq_part = ""
        if f.get("seq_first") is not None:
            if f.get("seq_last") is not None and f["seq_last"] != f["seq_first"]:
                seq_part = f", seq {f['seq_first']}..{f['seq_last']}"
            else:
                seq_part = f", seq {f['seq_first']}"
        dir_part = f.get("direction") or ""
        header_meta = f" ({dir_part}{seq_part})" if (dir_part or seq_part) else ""
        lines.append(f"[{sev}] {f['code']}{header_meta}")
        lines.append(f"  cause: {f['confidence']} - {f['cause']}")
        if f.get("evidence"):
            lines.append(f"  evidence: {', '.join(f['evidence'])}")
        if f.get("next_step"):
            lines.append(f"  next: {f['next_step']}")
    return "\n".join(lines)


def main(argv=None) -> int:
    parser = Exit3Parser(description="Diagnose FIX and market data logs.")
    parser.add_argument("--run-dir", required=True)
    parser.add_argument("--peer-log", default=None)
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)

    report = diagnose(args.run_dir, peer_log=args.peer_log)
    if args.json:
        print(json.dumps(report))
    else:
        print(format_text(report))
    return report["exit_code"]


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit:
        raise
    except Exception as exc:
        sys.stderr.write(f"doctor error: {exc}\n")
        raise SystemExit(3)
