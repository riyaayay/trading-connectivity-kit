#!/usr/bin/env python3
"""Independent FIX and feed log diagnostic tool (M4: orders, rejects, gaps, garbled, timeouts)."""
import argparse
import datetime
import json
import os
import sys

SOH = b"\x01"
SEVERITY_RANK = {"info": 0, "warn": 1, "action": 2}
APP_MSG_TYPES = {"D", "F", "8", "9", "j"}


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


def apply_gw_rules(wire: list, gw_events: list, peer_wire):
    findings = []

    # Index outbound orders and cancels by seq.
    seq_to_order = {}
    orders_sent = {}
    not_delivered = set()
    last_ts_ns = 0

    gw_sent_orig = {}   # seq -> wire rec
    gw_recv_orig = {}   # seq -> wire rec
    gw_recv_all = {}    # seq -> list[wire rec]
    gw_sent_all = {}    # seq -> list[wire rec]
    for w in wire:
        if w["ts_ns"] > last_ts_ns:
            last_ts_ns = w["ts_ns"]
        if w["direction"] == "GW->EXCH":
            gw_sent_all.setdefault(w["seq"], []).append(w)
            if not w["poss_dup"]:
                gw_sent_orig[w["seq"]] = w
                if w["msg_type"] == "D":
                    cid = w["tags"].get(11, "")
                    if cid:
                        seq_to_order[w["seq"]] = cid
                        orders_sent[cid] = w
                elif w["msg_type"] == "F":
                    orig = w["tags"].get(41, "")
                    if orig:
                        seq_to_order[w["seq"]] = orig
        else:
            gw_recv_all.setdefault(w["seq"], []).append(w)
            if not w["poss_dup"]:
                gw_recv_orig[w["seq"]] = w

    peer_sent_orig = {}  # EXCH->GW original
    peer_recv_orig = {}  # GW->EXCH original
    peer_sent_by_key = {}
    if peer_wire is not None:
        for pw in peer_wire:
            if pw["direction"] == "EXCH->GW" and not pw["poss_dup"]:
                peer_sent_orig[pw["seq"]] = pw
                eid = pw["tags"].get(17, "")
                if eid:
                    peer_sent_by_key[eid] = pw
                peer_sent_by_key[(pw["seq"], pw["msg_type"])] = pw
            elif pw["direction"] == "GW->EXCH" and not pw["poss_dup"]:
                peer_recv_orig[pw["seq"]] = pw

    # Gather event timeline info.
    garbled_events = []
    hb_timeout_indices = []
    inbound_episodes = []
    cur_ep = None
    last_garbled_before_ep = None
    saw_logon_refused = False
    saw_earlier_traffic = False
    journal_lost = False

    for idx, ev in enumerate(gw_events):
        ts_str = ev.get("ts")
        if ts_str:
            try:
                ts_ns = parse_iso_timestamp(ts_str)
                if ts_ns > last_ts_ns:
                    last_ts_ns = ts_ns
            except ValueError:
                pass
        name = ev.get("event")
        if name == "journal_created" and saw_earlier_traffic:
            journal_lost = True
        elif name in ("order_state", "resend_requested", "recovery_complete") or (
            name == "state_change" and ev.get("to") == "Active"
        ):
            saw_earlier_traffic = True

        if name == "order_not_delivered" and ev.get("cl_ord_id"):
            cid = ev["cl_ord_id"]
            not_delivered.add(cid)
            seq = ev.get("seq")
            ev_list = [ev["_evidence"]]
            if cid in orders_sent:
                ev_list.insert(0, orders_sent[cid]["evidence"])
            findings.append({
                "code": "ORDER_NOT_DELIVERED",
                "severity": "action",
                "cause": "not_resent_stale",
                "confidence": "confirmed",
                "direction": "GW->EXCH",
                "seq_first": seq,
                "seq_last": seq,
                "orders": [cid],
                "evidence": ev_list,
                "next_step": "Confirm with the exchange that it is not live and with the trader that it is still wanted, then enter a new order",
                "details": {
                    "age_ms": ev.get("age_ms"),
                    "limit_ms": ev.get("limit_ms"),
                },
            })
        elif name == "cancel_not_delivered" and ev.get("cl_ord_id"):
            cid = ev["cl_ord_id"]
            seq = ev.get("seq")
            findings.append({
                "code": "CANCEL_NOT_DELIVERED",
                "severity": "action",
                "cause": "not_resent_stale",
                "confidence": "confirmed",
                "direction": "GW->EXCH",
                "seq_first": seq,
                "seq_last": seq,
                "orders": [cid],
                "evidence": [ev["_evidence"]],
                "next_step": "The original order is still live. Cancel again",
                "details": {
                    "age_ms": ev.get("age_ms"),
                    "limit_ms": ev.get("limit_ms"),
                },
            })
        elif name == "garbled":
            garbled_events.append((idx, ev))
            last_garbled_before_ep = ev
        elif name == "logon_refused":
            saw_logon_refused = True
            text = ev.get("text", "")
            if "too low" in text.lower():
                findings.append({
                    "code": "SEQ_TOO_LOW",
                    "severity": "action",
                    "cause": "local_journal_lost" if journal_lost else "local_sequence_behind_peer",
                    "confidence": "likely" if journal_lost else "unknown",
                    "direction": "GW->EXCH",
                    "seq_first": None,
                    "seq_last": None,
                    "orders": [],
                    "evidence": [ev["_evidence"]],
                    "next_step": "Agree a sequence number or reset with the counterparty",
                    "details": {"text": text},
                })
        elif name == "action_needed" and ev.get("reason") == "seq_too_low":
            text = ev.get("detail", "")
            findings.append({
                "code": "SEQ_TOO_LOW",
                "severity": "action",
                "cause": "local_journal_lost" if journal_lost else "local_sequence_behind_peer",
                "confidence": "likely" if journal_lost else "unknown",
                "direction": "EXCH->GW",
                "seq_first": None,
                "seq_last": None,
                "orders": [],
                "evidence": [ev["_evidence"]],
                "next_step": "Agree a sequence number or reset with the counterparty",
                "details": {"text": text},
            })
        elif name == "heartbeat_timeout":
            hb_timeout_indices.append((idx, ev))
        elif name == "resend_requested":
            begin = int(ev.get("begin", 0))
            seen = int(ev.get("seen", 0))
            if cur_ep is None:
                cur_ep = {
                    "begin": begin,
                    "max_seen": seen,
                    "evidence": [ev["_evidence"]],
                    "garbled": last_garbled_before_ep is not None,
                    "garbled_ev": last_garbled_before_ep,
                    "complete": False,
                    "start_idx": idx,
                }
                last_garbled_before_ep = None
            else:
                if seen > cur_ep["max_seen"]:
                    cur_ep["max_seen"] = seen
                cur_ep["evidence"].append(ev["_evidence"])
        elif name == "recovery_complete" and cur_ep is not None:
            cur_ep["complete"] = True
            cur_ep["evidence"].append(ev["_evidence"])
            inbound_episodes.append(cur_ep)
            cur_ep = None
        elif name == "action_needed" and ev.get("reason") == "recovery_failed":
            findings.append({
                "code": "RECOVERY_FAILED",
                "severity": "action",
                "cause": "resend_not_completed",
                "confidence": "confirmed",
                "direction": "EXCH->GW",
                "seq_first": cur_ep["begin"] if cur_ep else None,
                "seq_last": cur_ep["max_seen"] - 1 if (cur_ep and cur_ep["max_seen"] > cur_ep["begin"]) else None,
                "orders": [],
                "evidence": [ev["_evidence"]],
                "next_step": "Ask the counterparty to check its resend",
                "details": {"detail": ev.get("detail", "")},
            })
            if cur_ep is not None:
                inbound_episodes.append(cur_ep)
                cur_ep = None
        elif name == "unexpected_execution":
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

    if cur_ep is not None:
        inbound_episodes.append(cur_ep)

    # GARBLED findings
    for _, ev in garbled_events:
        reason = ev.get("reason", "")
        if reason == "checksum":
            cause = "checksum_mismatch"
        elif reason == "body_length":
            cause = "length_mismatch"
        else:
            cause = "header_mismatch"
        findings.append({
            "code": "GARBLED",
            "severity": "warn",
            "cause": cause,
            "confidence": "confirmed",
            "direction": "EXCH->GW",
            "seq_first": None,
            "seq_last": None,
            "orders": [],
            "evidence": [ev["_evidence"]],
            "next_step": "Check network path or peer encoder",
            "details": {
                "reason": reason,
                "declared": ev.get("declared", ""),
                "computed": ev.get("computed", ""),
            },
        })

    # HEARTBEAT_TIMEOUT findings
    for idx, ev in hb_timeout_indices:
        came_back = any(
            e.get("event") == "state_change" and e.get("to") == "Active"
            for e in gw_events[idx + 1:]
        )
        severity = "warn" if came_back else "action"
        cause = "no_inbound_traffic"
        confidence = "unknown"
        evidence = [ev["_evidence"]]
        if peer_wire is not None:
            # Did peer send any EXCH->GW original that GW never received as original?
            missing_from_peer = [
                pw for seq, pw in sorted(peer_sent_orig.items())
                if seq not in gw_recv_orig
            ]
            if missing_from_peer:
                cause = "sent_by_peer_not_received"
                confidence = "confirmed"
                evidence.append(missing_from_peer[0]["evidence"])
        findings.append({
            "code": "HEARTBEAT_TIMEOUT",
            "severity": severity,
            "cause": cause,
            "confidence": confidence,
            "direction": "EXCH->GW",
            "seq_first": None,
            "seq_last": None,
            "orders": [],
            "evidence": evidence,
            "next_step": "Check connectivity and peer process",
            "details": {"silent_ms": ev.get("silent_ms", "")},
        })

    # FIX_GAP inbound (EXCH->GW) — one per recovery episode; skip if logon_refused.
    inbound_gap_ranges = []
    if not saw_logon_refused:
        for ep in inbound_episodes:
            seq_first = ep["begin"]
            seq_last = ep["max_seen"] - 1 if ep["max_seen"] > ep["begin"] else ep["begin"]
            evidence = list(ep["evidence"])

            if peer_wire is not None:
                missing_seqs = sorted(
                    s for s in peer_sent_orig
                    if seq_first <= s <= ep["max_seen"] and s not in gw_recv_orig
                )
                if missing_seqs:
                    seq_first = missing_seqs[0]
                    seq_last = missing_seqs[-1]
                    for s in missing_seqs:
                        evidence.append(peer_sent_orig[s]["evidence"])

            inbound_gap_ranges.append((seq_first, seq_last))

            # Collect orders and app message count in [seq_first, seq_last].
            gap_orders = []
            app_seqs = set()
            for s in range(seq_first, seq_last + 1):
                recs = list(gw_recv_all.get(s, []))
                if peer_wire is not None and s in peer_sent_orig:
                    recs.append(peer_sent_orig[s])
                for r in recs:
                    if r["msg_type"] in APP_MSG_TYPES:
                        app_seqs.add(s)
                        cid = r["tags"].get(41) or r["tags"].get(11, "")
                        if cid and cid not in gap_orders:
                            gap_orders.append(cid)

            if ep["garbled"]:
                if ep["garbled_ev"] is not None:
                    evidence.insert(0, ep["garbled_ev"]["_evidence"])
                if peer_wire is not None:
                    cause = "garbled_in_transit"
                    confidence = "confirmed"
                else:
                    cause = "follows_garbled_message"
                    confidence = "likely"
            else:
                if peer_wire is not None:
                    cause = "sent_but_not_received"
                    confidence = "confirmed"
                else:
                    cause = "not_received"
                    confidence = "unknown"

            findings.append({
                "code": "FIX_GAP",
                "severity": "warn",
                "cause": cause,
                "confidence": confidence,
                "direction": "EXCH->GW",
                "seq_first": seq_first,
                "seq_last": seq_last,
                "orders": gap_orders,
                "evidence": evidence,
                "next_step": "None if complete",
                "details": {"app_messages": len(app_seqs)},
            })

    # FIX_GAP outbound (GW->EXCH) — triggered by peer ResendRequest (35=2).
    seen_out_begins = {}
    outbound_gap_orders = set()
    resend_recv_events = [e for e in gw_events if e.get("event") == "resend_received"]
    rr_ev_idx = 0
    for w in wire:
        if w["direction"] != "EXCH->GW" or w["msg_type"] != "2":
            continue
        try:
            begin = int(w["tags"].get(7, "0"))
            end = int(w["tags"].get(16, "0"))
        except ValueError:
            continue
        last_sent = 0
        if rr_ev_idx < len(resend_recv_events):
            last_sent = int(resend_recv_events[rr_ev_idx].get("last_sent", 0))
            rr_ev_idx += 1
        if last_sent == 0:
            prior = [s for s, rec in gw_sent_orig.items() if rec["line"] <= w["line"]]
            last_sent = max(prior) if prior else begin

        # Deduplicate repeated ResendRequests for the same unresolved begin.
        if begin in seen_out_begins:
            continue
        seen_out_begins[begin] = True

        seq_first = begin
        seq_last = end if (end != 0 and end <= last_sent) else last_sent
        evidence = [w["evidence"]]

        if peer_wire is not None:
            missing_seqs = sorted(
                s for s in gw_sent_orig
                if seq_first <= s <= seq_last and s not in peer_recv_orig
            )
            if missing_seqs:
                seq_first = missing_seqs[0]
                seq_last = missing_seqs[-1]
            confidence = "confirmed"
        else:
            confidence = "likely"

        gap_orders = []
        app_count = 0
        for s in range(seq_first, seq_last + 1):
            rec = gw_sent_orig.get(s)
            if rec is not None and rec["msg_type"] in APP_MSG_TYPES:
                app_count += 1
                cid = rec["tags"].get(41) or rec["tags"].get(11, "")
                if cid and cid not in gap_orders:
                    gap_orders.append(cid)
                    outbound_gap_orders.add(cid)

        findings.append({
            "code": "FIX_GAP",
            "severity": "warn",
            "cause": "sent_but_not_received",
            "confidence": confidence,
            "direction": "GW->EXCH",
            "seq_first": seq_first,
            "seq_last": seq_last,
            "orders": gap_orders,
            "evidence": evidence,
            "next_step": "None if complete",
            "details": {"app_messages": app_count},
        })

    # Deduplicate inbound execution reports by ExecID and track first report per order.
    seen_exec_ids = set()
    first_report = {}

    def seq_in_gap(seq: int) -> bool:
        return any(a <= seq <= b for a, b in inbound_gap_ranges)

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
            if (delta_ns > 100_000_000 and not rep["poss_dup"]
                    and not seq_in_gap(rep["seq"]) and cid not in outbound_gap_orders):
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

    return findings


def apply_feed_rules(feed_events: list, feed_status):
    findings = []
    if not feed_events and feed_status is None:
        return findings

    dup_events = [e for e in feed_events if e.get("event") == "feed_duplicate"]
    reorder_events = [e for e in feed_events if e.get("event") == "feed_reorder_healed"]
    gap_events = [e for e in feed_events if e.get("event") == "feed_gap"]
    rec_events = [e for e in feed_events if e.get("event") == "feed_recovered"]
    broken_events = [e for e in feed_events if e.get("event") == "feed_broken"]

    rx_dropped = int(feed_status.get("rx_dropped", 0)) if feed_status else 0
    dup_count = int(feed_status.get("duplicate_packets", len(dup_events))) if feed_status else len(dup_events)
    reorder_count = int(feed_status.get("reorders_healed", len(reorder_events))) if feed_status else len(reorder_events)

    # Track unrecovered gaps so we emit FEED_UNRECOVERED only (no FEED_GAP) for them.
    broken_ranges = set()
    for ev in broken_events:
        sf = ev.get("seq_first")
        sl = ev.get("seq_last")
        broken_ranges.add((sf, sl))
        findings.append({
            "code": "FEED_UNRECOVERED",
            "severity": "action",
            "cause": "rerequest_unanswered" if ev.get("reason") != "buffer_limit" else "buffer_limit",
            "confidence": "confirmed",
            "direction": "FEED->ADAPTOR",
            "seq_first": sf,
            "seq_last": sl,
            "orders": [],
            "evidence": [f"feed/events.jsonl:{ev['_line']}"],
            "next_step": "Restart the feed; treat every book as wrong",
            "details": {
                "requests": ev.get("requests", 0),
                "reason": ev.get("reason", ""),
            },
        })

    for i, gev in enumerate(gap_events):
        sf = gev.get("seq_first")
        sl = gev.get("seq_last")
        if (sf, sl) in broken_ranges:
            continue
        rev = rec_events[i] if i < len(rec_events) else None
        if rev is None and broken_events:
            continue
        ev_list = [f"feed/events.jsonl:{gev['_line']}"]
        details = {}
        if rev is not None:
            ev_list.append(f"feed/events.jsonl:{rev['_line']}")
            details["types"] = rev.get("types", {})
            details["symbols"] = sorted(rev.get("symbols", []))
            if "ms" in rev:
                details["ms"] = rev["ms"]
        cause = "dropped_in_receive_buffer" if rx_dropped > 0 else "not_received"
        confidence = "likely" if rx_dropped > 0 else "unknown"
        findings.append({
            "code": "FEED_GAP",
            "severity": "warn",
            "cause": cause,
            "confidence": confidence,
            "direction": "FEED->ADAPTOR",
            "seq_first": sf,
            "seq_last": sl,
            "orders": [],
            "evidence": ev_list,
            "next_step": "None",
            "details": details,
        })

    if dup_count > 0 or reorder_count > 0:
        ev_list = [f"feed/events.jsonl:{e['_line']}" for e in (dup_events + reorder_events)]
        findings.append({
            "code": "FEED_SEQUENCING",
            "severity": "info",
            "cause": "duplicate_or_reordered_packets",
            "confidence": "confirmed",
            "direction": "FEED->ADAPTOR",
            "seq_first": None,
            "seq_last": None,
            "orders": [],
            "evidence": ev_list,
            "next_step": "None",
            "details": {
                "duplicate_packets": dup_count,
                "reorders_healed": reorder_count,
            },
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
    feed_status = read_status(os.path.join(feed_dir, "status.json")) if os.path.isdir(feed_dir) else None

    peer_wire = None
    if peer_log is not None:
        if not os.path.exists(peer_log):
            raise RuntimeError(f"peer log does not exist: {peer_log}")
        peer_wire = read_wire_log(peer_log, gw_sender, rel_label=os.path.basename(peer_log))

    findings = apply_gw_rules(wire, gw_events, peer_wire) + apply_feed_rules(feed_events, feed_status)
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
