#!/usr/bin/env python3
"""TCP FIX fault-injection proxy (M3: pass-through + delay_ms + times)."""
import argparse
import collections
import datetime
import json
import os
import selectors
import signal
import socket
import sys
import time

SOH = b"\x01"
SYNC = b"8=FIX"
TRAILER_LEN = 7


class Exit3Parser(argparse.ArgumentParser):
    def error(self, message):
        sys.stderr.write(f"faultproxy error: {message}\n")
        raise SystemExit(3)


def utc_iso_us() -> str:
    now = datetime.datetime.now(datetime.timezone.utc)
    return now.strftime("%Y-%m-%dT%H:%M:%S.%fZ")


def parse_host_port(spec: str):
    host, sep, port_str = spec.rpartition(":")
    if not sep or not host:
        raise ValueError(f"invalid host:port: {spec}")
    port = int(port_str)
    if port <= 0 or port > 65535:
        raise ValueError(f"invalid port: {port}")
    return host, port


def extract_frames(buf: bytearray):
    """Extract complete FIX frames while forwarding non-FIX bytes intact."""
    out = []
    while buf:
        if not buf.startswith(SYNC):
            idx = buf.find(SYNC)
            if idx == -1:
                keep = 0
                for k in range(min(len(SYNC) - 1, len(buf)), 0, -1):
                    if buf.endswith(SYNC[:k]):
                        keep = k
                        break
                emit_len = len(buf) - keep
                if emit_len > 0:
                    out.append((bytes(buf[:emit_len]), None))
                    del buf[:emit_len]
                break
            out.append((bytes(buf[:idx]), None))
            del buf[:idx]

        p9 = buf.find(b"\x019=")
        if p9 == -1:
            if len(buf) > 32:
                out.append((bytes(buf), None))
                buf.clear()
            break
        soh9 = buf.find(SOH, p9 + 3)
        if soh9 == -1:
            if len(buf) > 48:
                out.append((bytes(buf), None))
                buf.clear()
            break
        try:
            body_len = int(buf[p9 + 3:soh9])
        except ValueError:
            out.append((bytes(buf[:soh9 + 1]), None))
            del buf[:soh9 + 1]
            continue
        frame_len = soh9 + 1 + body_len + TRAILER_LEN
        if frame_len > 65536:
            out.append((bytes(buf[:soh9 + 1]), None))
            del buf[:soh9 + 1]
            continue
        if len(buf) < frame_len:
            break
        raw = bytes(buf[:frame_len])
        del buf[:frame_len]
        out.append((raw, parse_meta(raw)))
    return out


def parse_meta(raw: bytes) -> dict:
    tags = {}
    for part in raw.split(SOH):
        if b"=" in part:
            k, v = part.split(b"=", 1)
            tags[k] = v
    seq = 0
    try:
        seq = int(tags.get(b"34", b"0"))
    except ValueError:
        seq = 0
    return {
        "msg_type": tags.get(b"35", b"").decode("ascii", errors="replace"),
        "seq": seq,
        "poss_dup": tags.get(b"43", b"") == b"Y",
        "len": len(raw),
    }


def fault_matches(fault: dict, direction: str, meta: dict) -> bool:
    if fault.get("direction") != direction:
        return False
    m = fault.get("match", {})
    if "msg_type" in m and meta["msg_type"] != m["msg_type"]:
        return False
    if "seq" in m and meta["seq"] != int(m["seq"]):
        return False
    if "poss_dup" in m and bool(meta["poss_dup"]) != bool(m["poss_dup"]):
        return False
    return True


class FaultProxy:
    def __init__(self, listen_addr, upstream_addr, faults, log_path):
        self.listen_addr = listen_addr
        self.upstream_addr = upstream_addr
        self.faults = []
        for f in faults:
            fc = dict(f)
            fc["_remaining"] = int(f.get("times", 1))
            fc["_seen"] = 0
            self.faults.append(fc)
        self.log_path = log_path
        self.sel = selectors.DefaultSelector()
        self.stopping = False
        self.log_fp = None
        self.listen_sock = None
        self.pairs = {}  # fd -> state dict

    def log_record(self, rec: dict):
        self.log_fp.write(json.dumps(rec, separators=(",", ":")) + "\n")
        self.log_fp.flush()

    def close_conn(self, sock):
        fd = sock.fileno()
        info = self.pairs.pop(fd, None)
        try:
            self.sel.unregister(sock)
        except Exception:
            pass
        try:
            sock.close()
        except OSError:
            pass
        if info is not None:
            peer = info.get("peer")
            if peer is not None and peer.fileno() in self.pairs:
                self.close_conn(peer)

    def handle_peer_eof(self, info, peer_info):
        sock = info["sock"]
        info["eof"] = True
        if not peer_info["outbuf"] and not peer_info["delayed"]:
            self.close_conn(sock)
            return
        peer_info["close_after_flush"] = True
        self._update_interest(info)
        self._update_interest(peer_info)

    def handle_accept(self):
        try:
            client, _ = self.listen_sock.accept()
        except OSError:
            return
        client.setblocking(False)
        client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

        upstream = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        upstream.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        try:
            upstream.connect(self.upstream_addr)
        except OSError as exc:
            sys.stderr.write(f"faultproxy upstream connect failed: {exc}\n")
            client.close()
            upstream.close()
            return
        upstream.setblocking(False)

        c_info = {
            "sock": client,
            "peer": upstream,
            "direction": "gw_to_exch",
            "inbuf": bytearray(),
            "outbuf": bytearray(),
            "delayed": collections.deque(),
            "delay_until": 0.0,
            "blackhole": False,
            "eof": False,
            "close_after_flush": False,
        }
        u_info = {
            "sock": upstream,
            "peer": client,
            "direction": "exch_to_gw",
            "inbuf": bytearray(),
            "outbuf": bytearray(),
            "delayed": collections.deque(),
            "delay_until": 0.0,
            "blackhole": False,
            "eof": False,
            "close_after_flush": False,
        }
        self.pairs[client.fileno()] = c_info
        self.pairs[upstream.fileno()] = u_info
        self.sel.register(client, selectors.EVENT_READ, data=("conn", c_info))
        self.sel.register(upstream, selectors.EVENT_READ, data=("conn", u_info))

    def process_frame(self, info, peer_info, raw: bytes, meta):
        now = time.monotonic()
        direction = info["direction"]

        # Blackhole discards everything subsequent in this direction on this connection.
        if info["blackhole"]:
            return

        # If a delay is active on peer_info, hold subsequent messages behind it in order.
        if peer_info["delayed"] and now < peer_info["delay_until"]:
            peer_info["delayed"].append(raw)
            return

        if meta is not None:
            for fault in self.faults:
                if fault["_remaining"] <= 0:
                    continue
                if not fault_matches(fault, direction, meta):
                    continue
                fault["_seen"] += 1
                nth = fault.get("match", {}).get("nth")
                if nth is not None and fault["_seen"] < int(nth):
                    continue
                action = fault.get("action")
                if action in ("drop", "corrupt_checksum", "delay_ms", "blackhole"):
                    fault["_remaining"] -= 1
                    self.log_record({
                        "ts": utc_iso_us(),
                        "mono_ns": time.monotonic_ns(),
                        "fault_id": fault.get("id", ""),
                        "action": action,
                        "direction": direction,
                        "msg_type": meta["msg_type"],
                        "seq": meta["seq"],
                        "len": meta["len"],
                    })
                    if action == "drop":
                        return
                    if action == "blackhole":
                        info["blackhole"] = True
                        return
                    if action == "corrupt_checksum":
                        if len(raw) >= 7 and raw[-7:-4] == b"10=" and raw[-1:] == SOH:
                            old_csum = int(raw[-4:-1])
                            new_csum = (old_csum + 1) % 256
                            raw = raw[:-4] + f"{new_csum:03d}".encode("ascii") + SOH
                        peer_info["outbuf"].extend(raw)
                        return
                    if action == "delay_ms":
                        ms = float(fault.get("ms", 0))
                        peer_info["delay_until"] = now + ms / 1000.0
                        peer_info["delayed"].append(raw)
                        return

        peer_info["outbuf"].extend(raw)

    def flush_delayed(self):
        now = time.monotonic()
        min_wait = 0.05
        for info in list(self.pairs.values()):
            if not info["delayed"]:
                continue
            rem = info["delay_until"] - now
            if rem <= 0:
                while info["delayed"]:
                    info["outbuf"].extend(info["delayed"].popleft())
                info["delay_until"] = 0.0
                self._update_interest(info)
            elif rem < min_wait:
                min_wait = rem
        return min_wait

    def handle_io(self, info, mask):
        sock = info["sock"]
        peer = info["peer"]
        peer_info = self.pairs.get(peer.fileno())
        if peer_info is None:
            self.close_conn(sock)
            return

        if mask & selectors.EVENT_READ:
            try:
                data = sock.recv(16384)
            except BlockingIOError:
                data = None
            except OSError:
                self.close_conn(sock)
                return
            if data == b"":
                self.handle_peer_eof(info, peer_info)
                return
            if data:
                info["inbuf"].extend(data)
                for raw, meta in extract_frames(info["inbuf"]):
                    self.process_frame(info, peer_info, raw, meta)
                self._update_interest(peer_info)

        if mask & selectors.EVENT_WRITE and info["outbuf"]:
            try:
                sent = sock.send(info["outbuf"])
            except BlockingIOError:
                sent = 0
            except OSError:
                self.close_conn(sock)
                return
            if sent > 0:
                del info["outbuf"][:sent]
            if not info["outbuf"] and not info["delayed"] and info["close_after_flush"]:
                self.close_conn(sock)
                return
            self._update_interest(info)

    def _update_interest(self, info):
        sock = info["sock"]
        if sock.fileno() == -1 or sock.fileno() not in self.pairs:
            return
        events = 0
        if not info["eof"]:
            events |= selectors.EVENT_READ
        if info["outbuf"]:
            events |= selectors.EVENT_WRITE
        if events == 0:
            return
        try:
            self.sel.modify(sock, events, data=("conn", info))
        except (KeyError, ValueError, OSError):
            pass

    def run(self) -> int:
        os.makedirs(os.path.dirname(self.log_path), exist_ok=True)
        self.log_fp = open(self.log_path, "a", encoding="utf-8")
        self.log_fp.flush()

        self.listen_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listen_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listen_sock.bind(self.listen_addr)
        self.listen_sock.listen(16)
        self.listen_sock.setblocking(False)
        self.sel.register(self.listen_sock, selectors.EVENT_READ, data=("accept", None))

        def _stop(_sig, _frame):
            self.stopping = True

        signal.signal(signal.SIGINT, _stop)
        signal.signal(signal.SIGTERM, _stop)

        try:
            while not self.stopping:
                timeout = self.flush_delayed()
                events = self.sel.select(timeout=timeout)
                for key, mask in events:
                    kind, payload = key.data
                    if kind == "accept":
                        self.handle_accept()
                    else:
                        if key.fd in self.pairs:
                            self.handle_io(payload, mask)
                self.flush_delayed()
            return 0
        finally:
            for info in list(self.pairs.values()):
                if info["sock"].fileno() != -1:
                    self.close_conn(info["sock"])
            if self.listen_sock is not None:
                try:
                    self.sel.unregister(self.listen_sock)
                except Exception:
                    pass
                self.listen_sock.close()
            self.sel.close()
            if self.log_fp is not None:
                self.log_fp.close()


def main(argv=None) -> int:
    parser = Exit3Parser(description="TCP FIX fault injection proxy.")
    parser.add_argument("--listen", default="127.0.0.1:9878")
    parser.add_argument("--upstream", default="127.0.0.1:9880")
    parser.add_argument("--faults", default=None)
    parser.add_argument("--run-dir", required=True)
    args = parser.parse_args(argv)

    listen_addr = parse_host_port(args.listen)
    upstream_addr = parse_host_port(args.upstream)

    faults = []
    if args.faults and os.path.exists(args.faults):
        with open(args.faults, "r", encoding="utf-8") as f:
            data = json.load(f)
        faults = list(data.get("faults", []))

    log_path = os.path.join(args.run_dir, "faultproxy.jsonl")
    proxy = FaultProxy(listen_addr, upstream_addr, faults, log_path)
    return proxy.run()


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit:
        raise
    except Exception as exc:
        sys.stderr.write(f"faultproxy error: {exc}\n")
        raise SystemExit(3)
