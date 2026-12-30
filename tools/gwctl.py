#!/usr/bin/env python3
"""Control CLI for the FIX gateway unix socket."""
import argparse
import json
import os
import socket
import sys


class Exit3Parser(argparse.ArgumentParser):
    def error(self, message):
        sys.stderr.write(f"gwctl error: {message}\n")
        raise SystemExit(3)


def send_command(run_dir: str, line: str) -> dict:
    sock_path = os.path.join(run_dir, "gw", "gw.sock")
    if not os.path.exists(sock_path):
        raise RuntimeError(f"gateway socket not found: {sock_path}")
    payload = (line + "\n").encode("ascii")
    if len(payload) > 512:
        raise RuntimeError("request exceeds 512 bytes")

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5.0)
    try:
        if len(sock_path.encode("utf-8")) <= 107:
            s.connect(sock_path)
        else:
            # Linux AF_UNIX sun_path is capped at 107 bytes + NUL; connect via basename.
            cwd_fd = os.open(".", os.O_RDONLY)
            try:
                os.chdir(os.path.dirname(sock_path))
                s.connect(os.path.basename(sock_path))
            finally:
                os.fchdir(cwd_fd)
                os.close(cwd_fd)
        s.sendall(payload)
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

    raw = b"".join(chunks).decode("utf-8", errors="replace").strip()
    if not raw:
        raise RuntimeError("empty reply from gateway")
    return json.loads(raw)


def main(argv=None) -> int:
    parser = Exit3Parser(description="Control the FIX gateway over its unix socket.")
    parser.add_argument("--run-dir", required=True, help="Run directory containing gw/gw.sock")
    sub = parser.add_subparsers(dest="cmd", required=True)
    p_new = sub.add_parser("new")
    p_new.add_argument("symbol")
    p_new.add_argument("side", choices=["BUY", "SELL"])
    p_new.add_argument("qty")
    p_new.add_argument("price")
    p_cancel = sub.add_parser("cancel")
    p_cancel.add_argument("clordid")
    sub.add_parser("status")
    sub.add_parser("logout")
    sub.add_parser("logon")
    sub.add_parser("stop")

    args = parser.parse_args(argv)
    if args.cmd == "new":
        line = f"NEW {args.symbol} {args.side} {args.qty} {args.price}"
    elif args.cmd == "cancel":
        line = f"CANCEL {args.clordid}"
    else:
        line = args.cmd.upper()

    reply = send_command(args.run_dir, line)
    print(json.dumps(reply))

    if args.cmd == "status":
        return 0 if "component" in reply else 3
    if reply.get("ok") is True:
        return 0
    if reply.get("ok") is False:
        return 1
    return 3


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit:
        raise
    except Exception as exc:
        sys.stderr.write(f"gwctl error: {exc}\n")
        raise SystemExit(3)
