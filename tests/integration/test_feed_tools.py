import contextlib, gzip, json, pathlib, socket, struct, subprocess, sys, tempfile, time
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
from harness import ROOT, make_run_dir, run_tests, stop_proc
import itchlib as it

TMP = pathlib.Path(tempfile.mkdtemp())

def tool(name, *args):
    return subprocess.run([sys.executable, str(ROOT / "tools" / name), *map(str, args)],
                          capture_output=True, text=True, timeout=60)

def key(m):  # type, locate, timestamp, and every field the spec uses
    t = chr(m[0])
    cut = {"R": m[11:19], "E": m[11:23], "C": m[11:23] + m[32:36], "A": m[11:36], "F": m[11:40]}
    return (t, m[1:3], m[5:11], len(m), cut.get(t, m[11:]))

def fixture_tool():
    p = TMP / "f.itch"
    r = tool("make_fixture.py", "--out", p)
    assert r.returncode == 0, r.stderr
    got, want = it.unpack(p.read_bytes()), it.fixture()
    assert [key(m) for m in got] == [key(m) for m in want]

def ref_book():
    p = TMP / "r.itch"; p.write_bytes(it.pack(it.fixture()))
    for upto, rows in ((None, ["AAA,10.0200,100,10.0500,150", "BBB,20.0500,10,20.0800,500"]),
                       (6, ["AAA,10.0000,100,10.0500,200", "BBB,20.0000,300,,"])):
        args = ["--input", p, "--out", TMP / "b.csv", "--snapshots", TMP / "s.csv"]
        r = tool("ref_book.py", *args, *(["--upto", upto] if upto else []))
        assert r.returncode == 0, r.stderr
        lines = (TMP / "b.csv").read_text().split()[1:]
        assert [",".join(x.split(",")[:5]) for x in lines] == rows, lines

def slicer():
    ten = 10 * 3600 * 10**9
    keep = [it.S(it.T0, "O"), it.R(it.T0 + 1, 1, "AAA"), it.A(it.T0 + 3, 1, 1, "B", 5, "AAA", 10000),
            it.D(it.T0 + 5, 1, 1)]
    other = [it.R(it.T0 + 2, 2, "ZZZ"), it.A(it.T0 + 4, 2, 2, "B", 5, "ZZZ", 10000),
             it.msg("P", 1, it.T0 + 6, b"\0" * 33)]
    day = [keep[0], keep[1], other[0], keep[2], other[1], keep[3], other[2], it.D(ten, 1, 9)]
    (TMP / "d.gz").write_bytes(gzip.compress(it.pack(day)))
    r = tool("slice_itch.py", "--input", TMP / "d.gz", "--symbols", "AAA", "--until", "10:00:00",
             "--out", TMP / "slice.itch")
    assert r.returncode == 0, r.stderr
    assert it.unpack((TMP / "slice.itch").read_bytes()) == keep
    r = tool("slice_itch.py", "--input", TMP / "d.gz", "--symbols", "NOPE", "--until", "10:00:00",
             "--out", TMP / "none.itch")
    assert r.returncode == 3, r.returncode

@contextlib.contextmanager
def replay(faults=(), extra=()):
    d = make_run_dir("replay"); (d / "feed").mkdir()
    (d / "feed/events.jsonl").write_text('{"component":"feed","event":"feed_ready","ts":"x","mono_ns":1}\n')
    (d / "f.itch").write_bytes(it.pack(it.fixture()))
    (d / "f.json").write_text(json.dumps({"faults": list(faults)}))
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 26400)); s.settimeout(3)
    p = subprocess.Popen([sys.executable, str(ROOT / "tools/replay.py"), "--input", str(d / "f.itch"),
                          "--run-dir", str(d), "--faults", str(d / "f.json"),
                          "--max-msgs-per-packet", "2", "--linger", "3", *extra])
    try:
        yield s, d
    finally:
        stop_proc(p); s.close()

def parse(b):
    assert len(b) <= 1400 and b[:10] == b"KIT0000001", b[:10]
    seq, n = struct.unpack(">QH", b[10:20])
    msgs, i = [], 20
    for _ in range(0 if n == 0xFFFF else n):
        ln = int.from_bytes(b[i:i + 2], "big")
        msgs.append(b[i + 2:i + 2 + ln]); i += 2 + ln
    assert i == len(b)
    return seq, n, msgs

def data_packets(s):
    out = []
    while True:
        seq, n, msgs = parse(s.recv(2000))
        if n == 0xFFFF:
            assert seq == 19, seq
            return out
        if n:
            out.append((seq, msgs))

def packet_bytes():
    with replay() as (s, d):
        got = data_packets(s)
        assert [q for q, _ in got] == list(range(1, 19, 2))
        assert [key(m) for _, ms in got for m in ms] == [key(m) for m in it.fixture()]

def partial_reply():
    with replay() as (s, d):
        data_packets(s)
        r = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); r.settimeout(3)
        r.sendto(b"KIT0000001" + struct.pack(">QH", 7, 10), ("127.0.0.1", 26401))
        seq, n, msgs = parse(r.recv(2000))
        assert (seq, n) == (7, 2) and key(msgs[0]) == key(it.fixture()[6])
        r.close()

def no_rerequest():
    with replay(extra=["--no-rerequest"]) as (s, d):
        data_packets(s)
        r = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); r.settimeout(1)
        r.sendto(b"KIT0000001" + struct.pack(">QH", 7, 2), ("127.0.0.1", 26401))
        try:
            r.recv(2000)
            raise AssertionError("request was answered")
        except (socket.timeout, ConnectionError):
            pass
        finally:
            r.close()

def faults():
    for action, packet, want in (("drop", 4, [1, 3, 5, 9, 11, 13, 15, 17]),
                                 ("duplicate", 3, [1, 3, 5, 5, 7, 9, 11, 13, 15, 17]),
                                 ("swap_with_next", 6, [1, 3, 5, 7, 9, 13, 11, 15, 17])):
        with replay([{"id": "f1", "packet": packet, "action": action}]) as (s, d):
            got = [q for q, _ in data_packets(s)]
            assert got == want, (action, got)
            rec = [json.loads(x) for x in (d / "replay.jsonl").read_text().splitlines()]
            assert any(x.get("fault_id") == "f1" for x in rec), rec

run_tests([fixture_tool, ref_book, slicer, packet_bytes, partial_reply, no_rerequest, faults])