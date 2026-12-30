import datetime, pathlib, socket, subprocess, sys, time
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
from harness import make_run_dir, start_sim, stop_proc

def now():
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d-%H:%M:%S.%f")[:-3]

class Conn:
    def __enter__(self):
        self.sim = start_sim(make_run_dir("probe"))
        self.s = socket.create_connection(("127.0.0.1", 9880), 5)
        self.buf, self.closed = b"", False
        self.send("A", 1, [(98, 0), (108, 30)])
        assert self.expect("A"), "no logon reply"
        return self

    def __exit__(self, *a):
        self.s.close(); stop_proc(self.sim)

    def send(self, t, seq, fields=(), dup=False, bad=False):
        h = [(35, t), (34, seq), (49, "GW"), (56, "EXCH"), (52, now())]
        if dup:
            h += [(43, "Y"), (122, now())]
        body = "".join(f"{k}={v}\x01" for k, v in h + list(fields)).encode()
        m = b"8=FIX.4.4\x019=%d\x01" % len(body) + body
        self.s.sendall(m + b"10=%03d\x01" % ((sum(m) + bad) % 256))

    def order(self, seq, cid, dup=False, bad=False):
        self.send("D", seq, [(11, cid), (55, "ACME"), (54, 1), (60, now()), (38, 50),
                             (40, 2), (44, "10.0000")], dup, bad)

    def gapfill(self, seq, new):
        self.send("4", seq, [(123, "Y"), (36, new)], dup=True)

    def read(self, secs):
        end, out = time.time() + secs, []
        while time.time() < end and not self.closed:
            self.s.settimeout(max(0.01, end - time.time()))
            try:
                d = self.s.recv(65536)
            except socket.timeout:
                break
            except OSError:
                d = b""
            self.closed = not d
            self.buf += d
            while True:
                i = self.buf.find(b"\x0110=")
                if i < 0 or len(self.buf) < i + 8:
                    break
                raw, self.buf = self.buf[:i + 8], self.buf[i + 8:]
                out.append(dict(x.split("=", 1) for x in raw.decode("latin1").split("\x01") if x))
            if out:
                break
        return out

    def collect(self, secs=2):
        end, out = time.time() + secs, []
        while time.time() < end and not self.closed:
            out += self.read(end - time.time())
        return out

    def expect(self, t, secs=3):
        return [m for m in self.collect(secs) if m["35"] == t]

def P1():
    with Conn() as c:
        c.send("0", 3)
        r = c.expect("2")
        assert r and r[0]["7"] == "2" and r[0]["16"] == "0", r

def P2():
    with Conn() as c:
        c.send("0", 3); assert c.expect("2", 1)
        c.order(2, "O1", dup=True); c.gapfill(3, 4)
        assert c.expect("8")

def P3():
    with Conn() as c:
        c.order(2, "O1"); assert c.expect("8", 1)
        c.send("2", 3, [(7, 1), (16, 0)])
        got = c.collect()
        assert any(m["35"] == "4" and m.get("43") == "Y" for m in got), got
        assert any(m["35"] == "8" and m.get("43") == "Y" and "122" in m for m in got), got

def P4():
    with Conn() as c:
        c.order(2, "O1", bad=True)
        assert not c.collect(1)
        c.send("0", 3)
        r = c.expect("2")
        assert r and r[0]["7"] == "2", r

def P5():
    with Conn() as c:
        c.send("0", 1)
        r = c.expect("5")
        assert r and "MsgSeqNum too low, expecting 2 but received 1" in r[0]["58"], r
        assert c.closed

def compile_with(std):
    return subprocess.run(["g++", f"-std={std}", "-fsyntax-only", "-x", "c++", "-"],
                          input="#include <quickfix/Session.h>\n", capture_output=True, text=True)

def P6():
    r = compile_with("c++17")
    assert r.returncode != 0 and "dynamic exception" in r.stderr, r.stderr[:500]
    r = compile_with("c++14")
    assert r.returncode == 0, r.stderr[:500]

def P7():
    out = subprocess.run(["dpkg", "-L", "libquickfix-dev"], capture_output=True, text=True, check=True).stdout
    assert out and "FIX44.xml" not in out

def reports(msgs, cid):
    return [m for m in msgs if m["35"] == "8" and m.get("11") == cid]

def P8():
    with Conn() as c:
        c.order(3, "O2"); assert c.expect("2", 1)
        c.gapfill(2, 4)
        assert not reports(c.collect(), "O2"), "O2 executed despite single reset"
    with Conn() as c:
        c.order(3, "O2"); assert c.expect("2", 1)
        c.gapfill(2, 3); c.gapfill(3, 4)
        assert reports(c.collect(), "O2"), "O2 not executed with two resets"

def P9():
    with Conn() as c:
        c.send("0", 3); assert c.expect("2", 1)
        assert not c.expect("2", 3)
        c.send("0", 4)
        assert not c.expect("2", 1)

def P10():
    with Conn() as c:
        c.send("4", 2, [(36, 1)])
        assert c.expect("3")

if __name__ == "__main__":
    failed = 0
    tests = [P1, P2, P3, P4, P5, P6, P7, P8, P9, P10]
    for t in tests:
        try:
            t(); print(t.__name__, "PASS")
        except Exception as e:
            failed += 1; print(t.__name__, "FAIL", repr(e))
    print(f"{10 - failed} passed, {failed} failed")
    sys.exit(1 if failed else 0)