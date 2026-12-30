import struct

T0 = (9 * 3600 + 30 * 60) * 10**9

def msg(t, locate, ts, body=b""):
    return t.encode() + struct.pack(">HH", locate, 0) + ts.to_bytes(6, "big") + body

def stock(s):
    return s.ljust(8).encode()

def S(ts, ev): return msg("S", 0, ts, ev.encode())
def R(ts, loc, s): return msg("R", loc, ts, stock(s) + b" " * 20)
def A(ts, loc, ref, side, qty, s, px, mpid=None):
    body = struct.pack(">QcI", ref, side.encode(), qty) + stock(s) + struct.pack(">I", px)
    return msg("F" if mpid else "A", loc, ts, body + (mpid or "").encode())
def E(ts, loc, ref, qty): return msg("E", loc, ts, struct.pack(">QIQ", ref, qty, 1))
def C(ts, loc, ref, qty, px): return msg("C", loc, ts, struct.pack(">QIQcI", ref, qty, 2, b"Y", px))
def X(ts, loc, ref, qty): return msg("X", loc, ts, struct.pack(">QI", ref, qty))
def D(ts, loc, ref): return msg("D", loc, ts, struct.pack(">Q", ref))
def U(ts, loc, old, new, qty, px): return msg("U", loc, ts, struct.pack(">QQII", old, new, qty, px))

def fixture():
    steps = [
        (S, "O"), (R, 1, "AAA"), (R, 2, "BBB"),
        (A, 1, 1, "B", 100, "AAA", 100000), (A, 1, 2, "S", 200, "AAA", 100500),
        (A, 2, 3, "B", 300, "BBB", 200000), (A, 2, 4, "S", 400, "BBB", 201000, "TEST"),
        (S, "S"), (A, 1, 5, "B", 50, "AAA", 100100), (E, 1, 5, 20), (C, 1, 2, 50, 100400),
        (X, 2, 3, 100), (D, 2, 4), (A, 2, 6, "S", 500, "BBB", 200800),
        (U, 1, 1, 7, 120, 100200), (S, "Q"), (E, 1, 7, 20), (A, 2, 8, "B", 10, "BBB", 200500)]
    return [f(T0 + i * 10**6, *a) for i, (f, *a) in enumerate(steps)]

def pack(msgs):
    return b"".join(struct.pack(">H", len(m)) + m for m in msgs) + b"\0\0"

def unpack(data):
    out, i = [], 0
    while i + 2 <= len(data):
        n = int.from_bytes(data[i:i + 2], "big")
        i += 2
        if n == 0:
            assert i == len(data), "bytes after end marker"
            return out
        out.append(data[i:i + n]); i += n
    raise AssertionError("no zero length terminator")