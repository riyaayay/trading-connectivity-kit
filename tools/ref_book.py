#!/usr/bin/env python3
"""Independent Python reference order book for ITCH 5.0 BinaryFILE validation (§5.6)."""
import argparse
import collections
import os
import struct
import sys


class Exit3Parser(argparse.ArgumentParser):
    def error(self, message):
        sys.stderr.write(f"ref_book error: {message}\n")
        raise SystemExit(3)


def fmt_price(p: int) -> str:
    return f"{p // 10000}.{p % 10000:04d}"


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


def write_atomic(path: str, text: str):
    out_dir = os.path.dirname(os.path.abspath(path))
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    os.replace(tmp, path)


class RefBook:
    def __init__(self):
        self.orders = {}   # ref -> [symbol, side, shares, price]
        self.symbols = set()
        self.bids = collections.defaultdict(lambda: collections.defaultdict(int))
        self.asks = collections.defaultdict(lambda: collections.defaultdict(int))
        self.unknown_refs = 0

    def _side_map(self, sym: str, side: str):
        return self.bids[sym] if side == "B" else self.asks[sym]

    def _add(self, ref: int, sym: str, side: str, shares: int, price: int):
        self.symbols.add(sym)
        if shares <= 0:
            return
        self.orders[ref] = [sym, side, shares, price]
        self._side_map(sym, side)[price] += shares

    def _reduce(self, ref: int, shares: int):
        o = self.orders.get(ref)
        if o is None:
            self.unknown_refs += 1
            return
        sym, side, rem, price = o
        take = min(rem, shares)
        lvl = self._side_map(sym, side)
        lvl[price] -= take
        if lvl[price] <= 0:
            del lvl[price]
        new_rem = rem - take
        if new_rem <= 0:
            del self.orders[ref]
        else:
            o[2] = new_rem

    def _remove(self, ref: int):
        o = self.orders.pop(ref, None)
        if o is None:
            self.unknown_refs += 1
            return None
        sym, side, rem, price = o
        lvl = self._side_map(sym, side)
        lvl[price] -= rem
        if lvl[price] <= 0:
            del lvl[price]
        return sym, side

    def apply(self, msg: bytes):
        if not msg:
            return
        mt = msg[0:1]
        if mt == b"R" and len(msg) >= 19:
            sym = msg[11:19].decode("ascii", errors="ignore").strip()
            if sym:
                self.symbols.add(sym)
        elif mt in (b"A", b"F") and len(msg) >= 36:
            ref, side_b, shares, stock_b, price = struct.unpack_from(">QcI8sI", msg, 11)
            side = side_b.decode("ascii", errors="ignore")
            sym = stock_b.decode("ascii", errors="ignore").strip()
            self._add(ref, sym, side, shares, price)
        elif mt in (b"E", b"C") and len(msg) >= 23:
            ref, shares = struct.unpack_from(">QI", msg, 11)
            self._reduce(ref, shares)
        elif mt == b"X" and len(msg) >= 23:
            ref, shares = struct.unpack_from(">QI", msg, 11)
            self._reduce(ref, shares)
        elif mt == b"D" and len(msg) >= 19:
            (ref,) = struct.unpack_from(">Q", msg, 11)
            self._remove(ref)
        elif mt == b"U" and len(msg) >= 35:
            old_ref, new_ref, shares, price = struct.unpack_from(">QQII", msg, 11)
            prev = self._remove(old_ref)
            if prev is not None:
                sym, side = prev
                self._add(new_ref, sym, side, shares, price)

    def top(self, sym: str):
        bmap = self.bids[sym]
        amap = self.asks[sym]
        bid_px = bid_qty = ask_px = ask_qty = ""
        if bmap:
            bp = max(bmap)
            bid_px, bid_qty = fmt_price(bp), str(bmap[bp])
        if amap:
            ap = min(amap)
            ask_px, ask_qty = fmt_price(ap), str(amap[ap])
        return bid_px, bid_qty, ask_px, ask_qty


def main(argv=None) -> int:
    parser = Exit3Parser(description="Compute reference top-of-book CSVs from an ITCH BinaryFILE.")
    parser.add_argument("--input", required=True)
    parser.add_argument("--upto", type=int, default=0, help="Stop after N messages (0 = all)")
    parser.add_argument("--out", required=True)
    parser.add_argument("--snapshots", default=None)
    args = parser.parse_args(argv)

    book = RefBook()
    seq = 0
    saw_eos = False
    snap_rows = ["seq,symbol,bid_px,bid_qty,ask_px,ask_qty"]
    last_snap_seq = -1

    def record_snapshot(cur_seq: int):
        nonlocal last_snap_seq
        for sym in sorted(book.symbols):
            bp, bq, ap, aq = book.top(sym)
            snap_rows.append(f"{cur_seq},{sym},{bp},{bq},{ap},{aq}")
        last_snap_seq = cur_seq

    with open(args.input, "rb") as f:
        while True:
            if args.upto > 0 and seq >= args.upto:
                break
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
            seq += 1
            book.apply(msg)
            if args.snapshots and seq % 1000 == 0:
                record_snapshot(seq)

    if args.upto == 0 and not saw_eos:
        sys.stderr.write("ref_book warning: missing zero-length end-of-session marker\n")

    book_rows = ["symbol,bid_px,bid_qty,ask_px,ask_qty,state,last_seq"]
    for sym in sorted(book.symbols):
        bp, bq, ap, aq = book.top(sym)
        book_rows.append(f"{sym},{bp},{bq},{ap},{aq},LIVE,{seq}")
    write_atomic(args.out, "\n".join(book_rows) + "\n")

    if args.snapshots:
        if last_snap_seq != seq:
            record_snapshot(seq)
        write_atomic(args.snapshots, "\n".join(snap_rows) + "\n")

    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit:
        raise
    except Exception as exc:
        sys.stderr.write(f"ref_book error: {exc}\n")
        raise SystemExit(3)
