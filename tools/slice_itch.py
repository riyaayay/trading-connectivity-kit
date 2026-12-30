#!/usr/bin/env python3
"""Stream-slice a Nasdaq ITCH 5.0 BinaryFILE (.gz or raw) by symbols and cutoff time."""
import argparse
import collections
import gzip
import os
import struct
import sys

APP_TYPES = {b"A", b"F", b"E", b"C", b"X", b"D", b"U"}


class Exit3Parser(argparse.ArgumentParser):
    def error(self, message):
        sys.stderr.write(f"slice_itch error: {message}\n")
        raise SystemExit(3)


def parse_until_ns(spec: str) -> int:
    parts = spec.split(":")
    if len(parts) != 3:
        raise ValueError(f"invalid --until format (expected HH:MM:SS): {spec}")
    h, m, s = int(parts[0]), int(parts[1]), int(parts[2])
    if not (0 <= h <= 23 and 0 <= m <= 59 and 0 <= s <= 59):
        raise ValueError(f"invalid --until time: {spec}")
    return (h * 3600 + m * 60 + s) * 1_000_000_000


def open_binaryfile(path: str):
    with open(path, "rb") as probe:
        magic = probe.read(2)
    if magic == b"\x1f\x8b":
        return gzip.open(path, "rb")
    return open(path, "rb")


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


def main(argv=None) -> int:
    parser = Exit3Parser(description="Stream-slice a Nasdaq ITCH 5.0 day file.")
    parser.add_argument("--input", required=True)
    parser.add_argument("--symbols", required=True, help="Comma-separated ticker list")
    parser.add_argument("--until", required=True, help="Cutoff HH:MM:SS since midnight")
    parser.add_argument("--out", required=True)
    args = parser.parse_args(argv)

    symbols = {s.strip().upper() for s in args.symbols.split(",") if s.strip()}
    if not symbols:
        raise ValueError("no symbols provided")
    until_ns = parse_until_ns(args.until)

    out_dir = os.path.dirname(os.path.abspath(args.out))
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    tmp_out = args.out + ".tmp"

    chosen_locates = set()
    found_symbols = set()
    counts = collections.Counter()
    total_read = 0
    total_written = 0
    saw_eos = False

    try:
        with open_binaryfile(args.input) as inp, open(tmp_out, "wb") as outp:
            while True:
                len_bytes = read_exact(inp, 2)
                if not len_bytes:
                    break
                if len(len_bytes) < 2:
                    raise RuntimeError("truncated BinaryFILE length prefix")
                (mlen,) = struct.unpack(">H", len_bytes)
                if mlen == 0:
                    saw_eos = True
                    break
                msg = read_exact(inp, mlen)
                if len(msg) < mlen:
                    raise RuntimeError(f"truncated BinaryFILE message (wanted {mlen}, got {len(msg)})")
                total_read += 1
                if len(msg) < 11:
                    continue

                mtype = msg[0:1]
                (locate,) = struct.unpack_from(">H", msg, 1)
                ts_ns = int.from_bytes(msg[5:11], "big")
                if ts_ns >= until_ns:
                    break

                keep = False
                if mtype == b"S":
                    keep = True
                elif mtype == b"R" and len(msg) >= 19:
                    stock = msg[11:19].decode("ascii", errors="ignore").strip().upper()
                    if stock in symbols:
                        chosen_locates.add(locate)
                        found_symbols.add(stock)
                        keep = True
                elif mtype == b"H" and len(msg) >= 19:
                    stock = msg[11:19].decode("ascii", errors="ignore").strip().upper()
                    if stock in symbols:
                        keep = True
                elif mtype in APP_TYPES and locate in chosen_locates:
                    keep = True

                if keep:
                    outp.write(struct.pack(">H", len(msg)))
                    outp.write(msg)
                    counts[mtype.decode("ascii", errors="?")] += 1
                    total_written += 1

            outp.write(b"\x00\x00")

        if not saw_eos:
            sys.stderr.write("slice_itch warning: missing zero-length end-of-session marker\n")

        missing = sorted(symbols - found_symbols)
        if missing:
            os.unlink(tmp_out)
            raise RuntimeError(f"missing stock directory (R) for symbol(s): {', '.join(missing)}")

        os.replace(tmp_out, args.out)
    except Exception:
        if os.path.exists(tmp_out):
            try:
                os.unlink(tmp_out)
            except OSError:
                pass
        raise

    summary = " ".join(f"{k}={counts[k]}" for k in sorted(counts))
    print(f"sliced read={total_read} kept={total_written} {summary}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit:
        raise
    except Exception as exc:
        sys.stderr.write(f"slice_itch error: {exc}\n")
        raise SystemExit(3)
