#!/usr/bin/env python3
"""Independent FIX and feed log diagnostic tool (M3 order/reject rules)."""
import argparse
import datetime
import json
import os
import sys

SOH = b"\x01"
SEVERITY_RANK = {"info": 0, "warn": 1, "action": 2}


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


def parse_iso_timestamp(ts_str: str):
    if ts_str.endswith("Z"):
        ts_str = ts_str[:-1] + "+00:00"
    dt = datetime.datetime.fromisoformat(ts_str)
    return int(dt.timestamp() * 1_000_000_000)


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
            obj["_evidence"] = f"gw/events.jsonl:{lineno}"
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


def apply_m3_rules(wire: list, gw_events: list, peer_wire):
    findings = []

    # Map outbound seq -> order ClOrdID, and order ClOrdID -> sent wire record.
    seq_to_order = {}
    orders_sent = {}
    not_delivered = set()
    gap_windows = []  # (start_line, end_line) or (start_ts, end_ts)
    open_gap_start = None
    last_ts_ns = 0

    for w in wire:
        if w["ts_ns"] > last_ts_ns:
            last_ts_ns = w["ts_ns"]
        if w["direction"] == "GW->EXCH" and not w["poss_dup"]:
            if w["msg_type"] == "D":
                cid = w["tags"].get(11, "")
                if cid:
                    seq_to_order[w["seq"]] = cid
                    orders_sent[cid] = w
            elif w["msg_type"] == "F":
                orig = w["tags"].get(41, "")
                if orig:
                    seq_to_order[w["seq"]] = orig

    for ev in gw_events:
        ts_str = ev.get("ts")
        if ts_str:
            try:
                ts_ns = parse_iso_timestamp(ts_str)
                if ts_ns > last_ts_ns:
                    last_ts_ns = ts_ns
            except ValueError:
                pass
        name = ev.get("event")
        if name == "order_not_delivered" and ev.get("cl_ord_id"):
            not_delivered.add(ev["cl_ord_id"])
        elif name == "resend_requested" and open_gap_start is None:
            open_gap_start = ev.get("ts")
        elif name == "recovery_complete" and open_gap_start is not None:
            gap_windows.append((open_gap_start, ev.get("ts")))
            open_gap_start = None

    # Deduplicate inbound execution reports by ExecID and track first report per order.
    seen_exec_ids = set()
    first_report = {}
    peer_sent_by_key = {}
    if peer_wire is not None:
        for pw in peer_wire:
            if pw["direction"] == "EXCH->GW" and not pw["poss_dup"]:
                eid = pw["tags"].get(17, "")
                if eid:
                    peer_sent_by_key[eid] = pw
                peer_sent_by_key[(pw["seq"], pw["msg_type"])] = pw

    def in_gap_episode(w_ts_ns: int) -> bool:
        for s_iso, e_iso in gap_windows:
            try:
                if parse_iso_timestamp(s_iso) <= w_ts_ns <= parse_iso_timestamp(e_iso):
                    return True
            except Exception:
                pass
        return False

    for w in wire:
        if w["direction"] != "EXCH->GW":
            continue
        mt = w["msg_type"]
        tags = w["tags"]

        if mt == "8":
            eid = tags.get(17, "")
            if eid:
                if eid in seen_exec_ids:
                    continue
                seen_exec_ids.add(eid)
            cid = tags.get(41) or tags.get(11, "")
            if cid and cid not in first_report:
                first_report[cid] = w
            if tags.get(150) == "8":
                details = {}
                if tags.get(58):
                    details["text"] = tags[58]
                findings.append({
                    "code": "REJECT",
                    "severity": "warn",
                    "cause": "rejected_by_exchange",
                    "confidence": "confirmed",
                    "direction": "EXCH->GW",
                    "seq_first": w["seq"],
                    "seq_last": w["seq"],
                    "orders": [cid] if cid else [],
                    "evidence": [w["evidence"]],
                    "next_step": "Read the reject reason",
                    "details": details,
                })
        elif mt in ("3", "9", "j"):
            cid = ""
            if mt == "9":
                cid = tags.get(41) or tags.get(11, "")
            else:
                ref_str = tags.get(45, "")
                try:
                    cid = seq_to_order.get(int(ref_str), "")
                except ValueError:
                    cid = ""
            details = {}
            if tags.get(58):
                details["text"] = tags[58]
            findings.append({
                "code": "REJECT",
                "severity": "warn",
                "cause": "rejected_by_exchange",
                "confidence": "confirmed",
                "direction": "EXCH->GW",
                "seq_first": w["seq"],
                "seq_last": w["seq"],
                "orders": [cid] if cid else [],
                "evidence": [w["evidence"]],
                "next_step": "Read the reject reason",
                "details": details,
            })

    # SLOW_RESPONSE and ORDER_UNANSWERED.
    for cid, sent in orders_sent.items():
        rep = first_report.get(cid)
        if rep is None:
            if cid in not_delivered:
                continue
            if last_ts_ns - sent["ts_ns"] > 5_000_000_000:
                findings.append({
                    "code": "ORDER_UNANSWERED",
                    "severity": "action",
                    "cause": "no_execution_report",
                    "confidence": "unknown",
                    "direction": "GW->EXCH",
                    "seq_first": sent["seq"],
                    "seq_last": sent["seq"],
                    "orders": [cid],
                    "evidence": [sent["evidence"]],
                    "next_step": "Ask the exchange before resending",
                    "details": {},
                })
        else:
            delta_ns = rep["ts_ns"] - sent["ts_ns"]
            if delta_ns > 100_000_000 and not rep["poss_dup"] and not in_gap_episode(rep["ts_ns"]):
                cause = "response_over_threshold"
                confidence = "unknown"
                evidence = [sent["evidence"], rep["evidence"]]
                if peer_wire is not None:
                    eid = rep["tags"].get(17, "")
                    pw = peer_sent_by_key.get(eid) or peer_sent_by_key.get((rep["seq"], rep["msg_type"]))
                    if pw is not None:
                        transit_ns = rep["ts_ns"] - pw["ts_ns"]
                        if transit_ns > 100_000_000:
                            cause = "delayed_in_transit"
                            confidence = "confirmed"
                            evidence.append(pw["evidence"])
                findings.append({
                    "code": "SLOW_RESPONSE",
                    "severity": "warn",
                    "cause": cause,
                    "confidence": confidence,
                    "direction": "EXCH->GW",
                    "seq_first": rep["seq"],
                    "seq_last": rep["seq"],
                    "orders": [cid],
                    "evidence": evidence,
                    "next_step": "Compare both sides' timestamps",
                    "details": {"latency_ms": round(delta_ns / 1_000_000.0, 1)},
                })

    # UNEXPECTED_EXECUTION and ORDER_STATE_DISPUTED events.
    for ev in gw_events:
        name = ev.get("event")
        if name == "unexpected_execution":
            cid = ev.get("cl_ord_id", "")
            findings.append({
                "code": "UNEXPECTED_EXECUTION",
                "severity": "action",
                "cause": "state_disagrees_with_exchange",
                "confidence": "confirmed",
                "direction": "EXCH->GW",
                "seq_first": None,
                "seq_last": None,
                "orders": [cid] if cid else [],
                "evidence": [ev["_evidence"]],
                "next_step": "Reconcile with the exchange",
                "details": {"detail": ev.get("detail", "")},
            })
        elif name == "order_state_disputed":
            cid = ev.get("cl_ord_id", "")
            findings.append({
                "code": "ORDER_STATE_DISPUTED",
                "severity": "action",
                "cause": "state_disagrees_with_exchange",
                "confidence": "confirmed",
                "direction": "EXCH->GW",
                "seq_first": None,
                "seq_last": None,
                "orders": [cid] if cid else [],
                "evidence": [ev["_evidence"]],
                "next_step": "Reconcile with the exchange",
                "details": {"detail": ev.get("detail", "")},
            })

    return findings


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

    peer_wire = None
    if peer_log is not None:
        if not os.path.exists(peer_log):
            raise RuntimeError(f"peer log does not exist: {peer_log}")
        peer_wire = read_wire_log(peer_log, gw_sender, rel_label=os.path.basename(peer_log))

    findings = apply_m3_rules(wire, gw_events, peer_wire)
    findings.sort(key=lambda f: -SEVERITY_RANK.get(f["severity"], 0))
    exit_code = max((SEVERITY_RANK.get(f["severity"], 0) for f in findings), default=0)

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
        orders_part = f" {', '.join(f['orders'])}" if f.get("orders") else ""
        lines.append(f"[{sev}] {f['code']}{orders_part}{header_meta}")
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
