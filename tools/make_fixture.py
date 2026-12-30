#!/usr/bin/env python3
"""Generate the deterministic 18-message ITCH 5.0 scenario fixture (§5.7)."""
import argparse
import os
import struct
import sys

START_TS_NS = (9 * 3600 + 30 * 60) * 1_000_000_000  # 09:30:00
STEP_NS = 1_000_000  # 1 ms


class Exit3Parser(argparse.ArgumentParser):
    def error(self, message):
        sys.stderr.write(f"make_fixture error: {message}\n")
        raise SystemExit(3)


def sym8(name: str) -> bytes:
    return name.encode("ascii").ljust(8, b" ")


def hdr(mtype: bytes, locate: int, ts_ns: int) -> bytes:
    return struct.pack(">cHH", mtype, locate, 0) + ts_ns.to_bytes(6, "big")


def msg_s(ts_ns: int, event: bytes) -> bytes:
    return hdr(b"S", 0, ts_ns) + event


def msg_r(locate: int, ts_ns: int, stock: str) -> bytes:
    return hdr(b"R", locate, ts_ns) + sym8(stock) + (b" " * 20)


def msg_a(locate: int, ts_ns: int, ref: int, side: bytes, shares: int, stock: str, price_i4: int) -> bytes:
    return hdr(b"A", locate, ts_ns) + struct.pack(">QcI8sI", ref, side, shares, sym8(stock), price_i4)


def msg_f(locate: int, ts_ns: int, ref: int, side: bytes, shares: int, stock: str, price_i4: int, mpid: str) -> bytes:
    return msg_a(locate, ts_ns, ref, side, shares, stock, price_i4).replace(b"A", b"F", 1) + mpid.encode("ascii").ljust(4, b" ")


def msg_e(locate: int, ts_ns: int, ref: int, shares: int, match_num: int = 1) -> bytes:
    return hdr(b"E", locate, ts_ns) + struct.pack(">QIQ", ref, shares, match_num)


def msg_c(locate: int, ts_ns: int, ref: int, shares: int, price_i4: int, match_num: int = 1) -> bytes:
    return hdr(b"C", locate, ts_ns) + struct.pack(">QIQcI", ref, shares, match_num, b"Y", price_i4)


def msg_x(locate: int, ts_ns: int, ref: int, shares: int) -> bytes:
    return hdr(b"X", locate, ts_ns) + struct.pack(">QI", ref, shares)


def msg_d(locate: int, ts_ns: int, ref: int) -> bytes:
    return hdr(b"D", locate, ts_ns) + struct.pack(">Q", ref)


def msg_u(locate: int, ts_ns: int, old_ref: int, new_ref: int, shares: int, price_i4: int) -> bytes:
    return hdr(b"U", locate, ts_ns) + struct.pack(">QQII", old_ref, new_ref, shares, price_i4)


def build_fixture_messages() -> list:
    ts = lambda seq: START_TS_NS + (seq - 1) * STEP_NS
    msgs = [
        msg_s(ts(1), b"O"),
        msg_r(1, ts(2), "AAA"),
        msg_r(2, ts(3), "BBB"),
        msg_a(1, ts(4), 1, b"B", 100, "AAA", 100000),
        msg_a(1, ts(5), 2, b"S", 200, "AAA", 100500),
        msg_a(2, ts(6), 3, b"B", 300, "BBB", 200000),
        msg_f(2, ts(7), 4, b"S", 400, "BBB", 201000, "TEST"),
        msg_s(ts(8), b"S"),
        msg_a(1, ts(9), 5, b"B", 50, "AAA", 100100),
        msg_e(1, ts(10), 5, 20, match_num=1),
        msg_c(1, ts(11), 2, 50, 100400, match_num=2),
        msg_x(2, ts(12), 3, 100),
        msg_d(2, ts(13), 4),
        msg_a(2, ts(14), 6, b"S", 500, "BBB", 200800),
        msg_u(1, ts(15), 1, 7, 120, 100200),
        msg_s(ts(16), b"Q"),
        msg_e(1, ts(17), 7, 20, match_num=3),
        msg_a(2, ts(18), 8, b"B", 10, "BBB", 200500),
    ]
    expected_lens = [12, 39, 39, 36, 36, 36, 40, 12, 36, 31, 36, 23, 19, 36, 35, 12, 31, 36]
    assert [len(m) for m in msgs] == expected_lens, [len(m) for m in msgs]
    return msgs


def main(argv=None) -> int:
    parser = Exit3Parser(description="Write the 18-message ITCH 5.0 scenario fixture.")
    parser.add_argument("--out", required=True)
    args = parser.parse_args(argv)

    out_dir = os.path.dirname(os.path.abspath(args.out))
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    msgs = build_fixture_messages()
    tmp = args.out + ".tmp"
    with open(tmp, "wb") as f:
        for m in msgs:
            f.write(struct.pack(">H", len(m)))
            f.write(m)
        f.write(b"\x00\x00")
    os.replace(tmp, args.out)
    print(f"wrote {len(msgs)} messages to {args.out}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit:
        raise
    except Exception as exc:
        sys.stderr.write(f"make_fixture error: {exc}\n")
        raise SystemExit(3)
