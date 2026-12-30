#!/usr/bin/env python3
"""Measure order-to-execution-report RTT (p50/p99) over 10,000 paced orders after warm-up.

Connects gateway directly to sim_exchange (QuickFIX) over 127.0.0.1 loopback.
Measures monotonic time from gateway order_state PENDING_NEW to NEW (ack) and FILLED
in gw/events.jsonl. This includes QuickFIX FileStore/FileLog and the kernel TCP stack;
it is NOT low-latency trading performance.
"""
import argparse
import datetime
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def free_port() -> int:
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def send_cmd(sock_path: str, line: str) -> dict:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5.0)
    try:
        s.connect(sock_path)
        s.sendall((line + "\n").encode("ascii"))
        chunks = []
        while True:
            data = s.recv(4096)
            if not data:
                break
            chunks.append(data)
            if b"\n" in data:
                break
    finally:
        s.close()
    return json.loads(b"".join(chunks).decode("utf-8").strip())


def write_acceptor_cfg(run_dir: str, port: int) -> str:
    now = datetime.datetime.now(datetime.timezone.utc)
    start_t = (now - datetime.timedelta(hours=2)).strftime("%H:%M:%S")
    end_t = (now - datetime.timedelta(hours=2, seconds=1)).strftime("%H:%M:%S")
    tpl = open(os.path.join(ROOT, "sim", "acceptor.cfg.template")).read()
    body = (
        tpl.replace("{now_utc_minus_2h_minus_1s}", end_t)
           .replace("{now_utc_minus_2h}", start_t)
           .replace("{run_dir}", run_dir)
           .replace("{repo}", ROOT)
           .replace("SocketAcceptPort=9880", f"SocketAcceptPort={port}")
    )
    os.makedirs(os.path.join(run_dir, "exch", "store"), exist_ok=True)
    os.makedirs(os.path.join(run_dir, "exch", "log"), exist_ok=True)
    cfg_path = os.path.join(run_dir, "acceptor.cfg")
    with open(cfg_path, "w") as f:
        f.write(body)
    return cfg_path


def wait_for_active(sock_path: str, timeout: float = 10.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if os.path.exists(sock_path):
            try:
                st = send_cmd(sock_path, "STATUS")
                if st.get("state") == "Active":
                    return
            except Exception:
                pass
        time.sleep(0.05)
    raise RuntimeError("timeout waiting for gateway Active")


def percentile(sorted_vals, pct: float) -> float:
    idx = int(round((pct / 100.0) * (len(sorted_vals) - 1)))
    idx = max(0, min(len(sorted_vals) - 1, idx))
    return sorted_vals[idx]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", default=os.path.join(ROOT, "build"))
    parser.add_argument("--warmup", type=int, default=200)
    parser.add_argument("--orders", type=int, default=10000)
    parser.add_argument("--pace-us", type=int, default=0,
                        help="Optional pause between orders in microseconds (0 = sequential paced by fill)")
    args = parser.parse_args()

    sim_bin = os.path.join(args.build_dir, "sim_exchange")
    gw_bin = os.path.join(args.build_dir, "gateway")
    conf_path = os.path.join(ROOT, "config", "gateway.conf")
    run_dir = tempfile.mkdtemp(prefix="bench_rtt_")

    sim_proc = None
    gw_proc = None
    try:
        port = free_port()
        cfg_path = write_acceptor_cfg(run_dir, port)
        sim_proc = subprocess.Popen(
            [sim_bin, cfg_path],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        time.sleep(0.2)

        gw_proc = subprocess.Popen(
            [gw_bin, "--config", conf_path, "--run-dir", run_dir,
             "--port", str(port), "--heartbtint", "60", "--stale-after", "60"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        sock_path = os.path.join(run_dir, "gw", "gw.sock")
        events_path = os.path.join(run_dir, "gw", "events.jsonl")
        wait_for_active(sock_path)

        total = args.warmup + args.orders
        with open(events_path, "r") as ef:
            ef.seek(0, os.SEEK_END)
            t_start = time.monotonic()

            ack_us = []
            fill_us = []

            for i in range(total):
                reply = send_cmd(sock_path, "NEW ACME BUY 50 10.0000")
                if not reply.get("ok"):
                    raise RuntimeError(f"order {i} failed: {reply}")
                cid = reply["cl_ord_id"]

                t_pend = None
                t_new = None
                t_fill = None
                buf = ""
                deadline = time.monotonic() + 5.0
                while t_fill is None:
                    chunk = ef.readline()
                    if not chunk:
                        if time.monotonic() > deadline:
                            raise RuntimeError(f"timeout waiting for fill on {cid}")
                        time.sleep(0.00005)
                        continue
                    buf += chunk
                    if not buf.endswith("\n"):
                        continue
                    ev = json.loads(buf)
                    buf = ""
                    if ev.get("event") == "order_state" and ev.get("cl_ord_id") == cid:
                        to = ev.get("to")
                        if to == "PENDING_NEW":
                            t_pend = ev["mono_ns"]
                        elif to == "NEW":
                            t_new = ev["mono_ns"]
                        elif to == "FILLED":
                            t_fill = ev["mono_ns"]

                if i >= args.warmup and t_pend is not None and t_new is not None and t_fill is not None:
                    ack_us.append((t_new - t_pend) / 1000.0)
                    fill_us.append((t_fill - t_pend) / 1000.0)

                if args.pace_us > 0:
                    time.sleep(args.pace_us / 1_000_000.0)

            elapsed_s = time.monotonic() - t_start

        send_cmd(sock_path, "STOP")
        gw_proc.wait(timeout=5)
        sim_proc.terminate()
        sim_proc.wait(timeout=5)

        ack_us.sort()
        fill_us.sort()
        print(
            f"bench_rtt: warmup={args.warmup} orders={args.orders} total_elapsed_s={elapsed_s:.3f} "
            f"ack_p50_us={percentile(ack_us, 50):.1f} ack_p99_us={percentile(ack_us, 99):.1f} "
            f"ack_max_us={ack_us[-1]:.1f} "
            f"fill_p50_us={percentile(fill_us, 50):.1f} fill_p99_us={percentile(fill_us, 99):.1f} "
            f"fill_max_us={fill_us[-1]:.1f}"
        )
        return 0
    finally:
        if gw_proc is not None and gw_proc.poll() is None:
            gw_proc.kill()
        if sim_proc is not None and sim_proc.poll() is None:
            sim_proc.kill()
        shutil.rmtree(run_dir, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
