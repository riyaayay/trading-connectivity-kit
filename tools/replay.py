#!/usr/bin/env python3
"""MoldUDP64 unicast replayer with packet faults and re-request server (§5.4, §6)."""
import argparse
import datetime
import json
import os
import select
import signal
import socket
import struct
import sys
import time

MOLD_HDR_LEN = 20
EOS_COUNT = 0xFFFF


class Exit3Parser(argparse.ArgumentParser):
    def error(self, message):
        sys.stderr.write(f"replay error: {message}\n")
        raise SystemExit(3)


def utc_iso_us() -> str:
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%fZ")


def parse_host_port(spec: str):
    host, sep, port_str = spec.rpartition(":")
    if not sep or not host:
        raise ValueError(f"invalid host:port: {spec}")
    port = int(port_str)
    if port <= 0 or port > 65535:
        raise ValueError(f"invalid port: {port}")
    return host, port


def read_exact(fp, n: int) -> bytes:
    chunks = []
    rem = n
    while rem > 0:
        b = fp.read(rem)
        if not b:
            break
        chunks.append(b)
        rem -= len(b)
    return b"".join(chunks)


def load_messages(path: str) -> list:
    msgs = []
    saw_eos = False
    with open(path, "rb") as f:
        while True:
            lb = read_exact(f, 2)
            if not lb:
                break
            if len(lb) < 2:
                raise RuntimeError("truncated BinaryFILE length prefix")
            (mlen,) = struct.unpack(">H", lb)
            if mlen == 0:
                saw_eos = True
                break
            msg = read_exact(f, mlen)
            if len(msg) < mlen:
                raise RuntimeError("truncated BinaryFILE message")
            msgs.append(msg)
    if not saw_eos:
        sys.stderr.write("replay warning: missing zero-length end-of-session marker\n")
    return msgs


def build_mold_packet(session: bytes, first_seq: int, msgs: list) -> bytes:
    buf = bytearray(struct.pack(">10sQH", session, first_seq, len(msgs)))
    for m in msgs:
        buf.extend(struct.pack(">H", len(m)))
        buf.extend(m)
    return bytes(buf)


def build_control_packet(session: bytes, next_seq: int, count: int) -> bytes:
    return struct.pack(">10sQH", session, next_seq, count)


def packetize(msgs: list, max_payload: int, max_msgs_per_pkt: int) -> list:
    """Return list of (first_seq, [msg, ...]) packets starting at seq 1."""
    packets = []
    cur = []
    cur_bytes = MOLD_HDR_LEN
    cur_first = 1
    for i, m in enumerate(msgs, start=1):
        need = 2 + len(m)
        if MOLD_HDR_LEN + need > max_payload:
            raise RuntimeError(f"single message seq {i} exceeds max_payload={max_payload}")
        full_bytes = cur and (cur_bytes + need > max_payload)
        full_count = cur and max_msgs_per_pkt > 0 and len(cur) >= max_msgs_per_pkt
        if full_bytes or full_count:
            packets.append((cur_first, cur))
            cur = []
            cur_bytes = MOLD_HDR_LEN
            cur_first = i
        cur.append(m)
        cur_bytes += need
    if cur:
        packets.append((cur_first, cur))
    return packets


def build_reply_slice(msgs: list, req_seq: int, req_count: int, max_payload: int, max_msgs_per_pkt: int):
    if req_seq < 1 or req_seq > len(msgs) or req_count <= 0:
        return []
    out = []
    used = MOLD_HDR_LEN
    limit = req_count
    if max_msgs_per_pkt > 0:
        limit = min(limit, max_msgs_per_pkt)
    idx = req_seq - 1
    while idx < len(msgs) and len(out) < limit:
        m = msgs[idx]
        need = 2 + len(m)
        if used + need > max_payload:
            break
        out.append(m)
        used += need
        idx += 1
    return out


def wait_for_feed_ready(run_dir: str, stopping_fn):
    ev_path = os.path.join(run_dir, "feed", "events.jsonl")
    while not stopping_fn():
        if os.path.exists(ev_path):
            try:
                with open(ev_path, "r", encoding="utf-8") as f:
                    for line in f:
                        line = line.strip()
                        if not line:
                            continue
                        obj = json.loads(line)
                        if obj.get("event") == "feed_ready":
                            return True
            except Exception:
                pass
        time.sleep(0.02)
    return False


def main(argv=None) -> int:
    parser = Exit3Parser(description="Replay an ITCH 5.0 BinaryFILE over MoldUDP64/UDP.")
    parser.add_argument("--input", required=True)
    parser.add_argument("--run-dir", required=True)
    parser.add_argument("--data", default="127.0.0.1:26400")
    parser.add_argument("--rerequest", default="127.0.0.1:26401")
    parser.add_argument("--session", default="KIT0000001")
    parser.add_argument("--pps", type=float, default=2000.0)
    parser.add_argument("--max-payload", type=int, default=1400)
    parser.add_argument("--max-msgs-per-packet", type=int, default=0)
    parser.add_argument("--faults", default=None)
    parser.add_argument("--no-rerequest", action="store_true")
    parser.add_argument("--linger", type=float, default=3.0)
    args = parser.parse_args(argv)

    session_b = args.session.encode("ascii")
    if len(session_b) != 10:
        raise ValueError("session must be exactly 10 ASCII bytes")
    if args.pps <= 0:
        raise ValueError("--pps must be > 0")
    if args.max_payload <= MOLD_HDR_LEN:
        raise ValueError("--max-payload must exceed 20 bytes")

    data_addr = parse_host_port(args.data)
    rereq_addr = parse_host_port(args.rerequest)

    faults_by_pkt = {}
    if args.faults and os.path.exists(args.faults):
        with open(args.faults, "r", encoding="utf-8") as f:
            fdata = json.load(f)
        for flt in fdata.get("faults", []):
            faults_by_pkt[int(flt["packet"])] = flt

    msgs = load_messages(args.input)
    packets = packetize(msgs, args.max_payload, args.max_msgs_per_packet)
    next_seq_after_data = len(msgs) + 1

    os.makedirs(args.run_dir, exist_ok=True)
    log_path = os.path.join(args.run_dir, "replay.jsonl")
    log_fp = open(log_path, "a", encoding="utf-8")

    def log_rec(rec: dict):
        rec_full = {"ts": utc_iso_us(), "mono_ns": time.monotonic_ns(), **rec}
        log_fp.write(json.dumps(rec_full, separators=(",", ":")) + "\n")
        log_fp.flush()

    stopping = False

    def _stop(_sig, _frame):
        nonlocal stopping
        stopping = True

    signal.signal(signal.SIGINT, _stop)
    signal.signal(signal.SIGTERM, _stop)

    data_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    req_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    req_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    req_sock.bind(rereq_addr)
    req_sock.setblocking(False)

    def poll_requests(timeout_s: float) -> bool:
        handled_any = False
        deadline = time.monotonic() + max(0.0, timeout_s)
        while not stopping:
            rem = deadline - time.monotonic()
            if rem <= 0 and handled_any:
                break
            r, _, _ = select.select([req_sock], [], [], max(0.0, rem))
            if not r:
                break
            try:
                pkt, addr = req_sock.recvfrom(2048)
            except BlockingIOError:
                break
            if len(pkt) != MOLD_HDR_LEN:
                log_rec({"action": "request_ignored", "reason": "bad_length", "len": len(pkt)})
                continue
            r_sess, r_seq, r_count = struct.unpack(">10sQH", pkt)
            if r_sess != session_b:
                log_rec({"action": "request_ignored", "reason": "bad_session", "seq_first": r_seq, "count": r_count})
                continue
            if args.no_rerequest:
                log_rec({"action": "request_ignored", "reason": "no_rerequest", "seq_first": r_seq, "count": r_count})
                handled_any = True
                continue
            slice_msgs = build_reply_slice(msgs, r_seq, r_count, args.max_payload, args.max_msgs_per_packet)
            if not slice_msgs:
                log_rec({"action": "request_ignored", "reason": "empty_range", "seq_first": r_seq, "count": r_count})
                continue
            reply = build_mold_packet(session_b, r_seq, slice_msgs)
            req_sock.sendto(reply, addr)
            log_rec({"action": "retransmit", "seq_first": r_seq, "count": len(slice_msgs)})
            handled_any = True
        return handled_any

    try:
        if not wait_for_feed_ready(args.run_dir, lambda: stopping):
            return 0

        interval = 1.0 / args.pps
        next_send = time.monotonic()
        last_send = time.monotonic()

        i = 0
        while i < len(packets) and not stopping:
            wait_s = next_send - time.monotonic()
            if wait_s > 0:
                poll_requests(wait_s)
                if stopping:
                    break
            elif time.monotonic() - last_send >= 1.0:
                data_sock.sendto(build_control_packet(session_b, packets[i][0], 0), data_addr)
                last_send = time.monotonic()

            pkt_num = i + 1  # 1-based data packet number
            first_seq, pmsgs = packets[i]
            flt = faults_by_pkt.pop(pkt_num, None)

            if flt is not None:
                action = flt.get("action")
                log_rec({
                    "fault_id": flt.get("id", ""),
                    "action": action,
                    "packet": pkt_num,
                    "seq_first": first_seq,
                    "count": len(pmsgs),
                })
                if action == "drop":
                    i += 1
                    next_send += interval
                    continue
                elif action == "duplicate":
                    raw = build_mold_packet(session_b, first_seq, pmsgs)
                    data_sock.sendto(raw, data_addr)
                    data_sock.sendto(raw, data_addr)
                    last_send = time.monotonic()
                    i += 1
                    next_send += interval
                    continue
                elif action == "swap_with_next":
                    if i + 1 < len(packets):
                        f2, m2 = packets[i + 1]
                        data_sock.sendto(build_mold_packet(session_b, f2, m2), data_addr)
                        data_sock.sendto(build_mold_packet(session_b, first_seq, pmsgs), data_addr)
                        last_send = time.monotonic()
                        i += 2
                        next_send += interval
                        continue
                    # Fall through to normal send if no next packet.

            data_sock.sendto(build_mold_packet(session_b, first_seq, pmsgs), data_addr)
            last_send = time.monotonic()
            i += 1
            next_send += interval

        # End of session + linger loop; each handled request restarts linger.
        linger_end = time.monotonic() + args.linger
        next_eos = time.monotonic()
        while not stopping and time.monotonic() < linger_end:
            now = time.monotonic()
            if now >= next_eos:
                data_sock.sendto(build_control_packet(session_b, next_seq_after_data, EOS_COUNT), data_addr)
                next_eos = now + 1.0
            sleep_s = min(0.1, max(0.0, next_eos - time.monotonic()), max(0.0, linger_end - time.monotonic()))
            if poll_requests(sleep_s):
                linger_end = time.monotonic() + args.linger
        return 0
    finally:
        data_sock.close()
        req_sock.close()
        log_fp.close()


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit:
        raise
    except Exception as exc:
        sys.stderr.write(f"replay error: {exc}\n")
        raise SystemExit(3)
