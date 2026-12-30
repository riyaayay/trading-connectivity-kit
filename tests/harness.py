import datetime, json, os, pathlib, signal, subprocess, sys, time

ROOT = pathlib.Path(__file__).resolve().parents[1]

def listening(port):
    for f in ("/proc/net/tcp", "/proc/net/tcp6"):
        for line in open(f).read().splitlines()[1:]:
            p = line.split()
            if p[3] == "0A" and int(p[1].split(":")[1], 16) == port:
                return True
    return False

def wait(pred, timeout=10, what="condition"):
    end = time.time() + timeout
    while time.time() < end:
        v = pred()
        if v:
            return v
        time.sleep(0.05)
    raise AssertionError("timeout waiting for " + what)

def make_run_dir(name):
    ts = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%S%f")
    d = ROOT / "runs" / f"{ts}-{name}"
    for sub in ("gw", "exch/store", "exch/log"):
        (d / sub).mkdir(parents=True, exist_ok=True)
    return d

def start_sim(run_dir):
    t = datetime.datetime.now(datetime.timezone.utc) - datetime.timedelta(hours=2)
    text = (ROOT / "sim/acceptor.cfg.template").read_text()
    for k, v in {"{now_utc_minus_2h}": t.strftime("%H:%M:%S"),
                 "{now_utc_minus_2h_minus_1s}": (t - datetime.timedelta(seconds=1)).strftime("%H:%M:%S"),
                 "{run_dir}": str(run_dir), "{repo}": str(ROOT)}.items():
        text = text.replace(k, v)
    cfg = run_dir / "acceptor.cfg"
    cfg.write_text(text)
    wait(lambda: not listening(9880), what="port 9880 free")
    p = subprocess.Popen([str(ROOT / "build/sim_exchange"), str(cfg)],
                         stdout=subprocess.DEVNULL, stderr=open(run_dir / "sim.err", "a"))
    wait(lambda: listening(9880), what="simulator")
    return p

def stop_proc(p, sig=signal.SIGTERM):
    if p and p.poll() is None:
        p.send_signal(sig)
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            p.kill(); p.wait()

class Kit:
    def __init__(self, name, gateway=None, faults=(), env=None):
        self.dir = make_run_dir(name)
        self.opts = dict(gateway or {})
        self.ids, self.gw, self.proxy, self.sim = [], None, None, None
        (self.dir / "faults.json").write_text(json.dumps({"faults": list(faults)}))
        try:
            self.sim = start_sim(self.dir)
            wait(lambda: not listening(9878), what="port 9878 free")
            self.proxy = subprocess.Popen(
                [sys.executable, str(ROOT / "tools/faultproxy.py"), "--listen", "127.0.0.1:9878",
                 "--upstream", "127.0.0.1:9880", "--faults", str(self.dir / "faults.json"),
                 "--run-dir", str(self.dir)], stderr=open(self.dir / "proxy.err", "a"))
            wait(lambda: listening(9878), what="proxy")
            self.start_gateway(env=env)
        except BaseException:
            self.close()
            raise

    def start_gateway(self, env=None, extra=()):
        cmd = [str(ROOT / "build/gateway"), "--config", str(ROOT / "config/gateway.conf"),
               "--run-dir", str(self.dir)]
        for k, v in self.opts.items():
            cmd += ["--" + k.replace("_s", "").replace("_", "-") if k.endswith("_s")
                    else "--" + k.replace("_", "-"), str(v)]
        self.gw = subprocess.Popen(cmd + list(extra), env={**os.environ, **(env or {})},
                                   stderr=open(self.dir / "gw.err", "a"))

    def ctl(self, *args):
        r = subprocess.run([sys.executable, str(ROOT / "tools/gwctl.py"), "--run-dir",
                            str(self.dir), *map(str, args)], capture_output=True, text=True, timeout=10)
        try:
            return r.returncode, json.loads(r.stdout.strip().splitlines()[-1])
        except (ValueError, IndexError):
            return r.returncode, {}

    def status(self):
        try:
            return json.loads((self.dir / "gw/status.json").read_text())
        except (OSError, ValueError):
            return {}

    def events(self, name=None):
        f = self.dir / "gw/events.jsonl"
        lines = f.read_text().split("\n")[:-1] if f.exists() else []
        ev = [json.loads(x) for x in lines if x]
        return [e for e in ev if name is None or e["event"] == name]

    def wire(self, path=None):
        f = path or self.dir / "gw/wire.log"
        out = []
        for line in (f.read_bytes().split(b"\n") if f.exists() else []):
            if b" : " in line:
                body = line.split(b" : ", 1)[1].decode("latin1")
                out.append(dict(x.split("=", 1) for x in body.split("\x01") if "=" in x))
        return out

    def peer_log(self):
        return next((self.dir / "exch/log").glob("*.messages.current.log"), None)

    def wait_state(self, s, t=10):
        wait(lambda: self.status().get("state") == s, t, "state " + s)

    def new(self, symbol="ACME", qty=50, side="BUY", price="10.0000"):
        def send():
            code, r = self.ctl("new", symbol, side, qty, price)
            return r.get("cl_ord_id") if code == 0 else None
        self.ids.append(wait(send, what="order accepted"))
        return self.ids[-1]

    def order(self, cid):
        return next((o for o in self.status().get("orders", []) if o["cl_ord_id"] == cid), {})

    def wait_order(self, cid, state, t=10):
        wait(lambda: self.order(cid).get("state") == state, t, f"{cid} {state}")

    def doctor(self, peer=False):
        cmd = [sys.executable, str(ROOT / "tools/doctor.py"), "--run-dir", str(self.dir), "--json"]
        if peer:
            cmd += ["--peer-log", str(self.peer_log())]
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
        assert r.returncode in (0, 1, 2), "doctor failed: " + r.stderr
        return r.returncode, json.loads(r.stdout)["findings"]

    def close(self):
        for p in (self.gw, self.proxy, self.sim):
            stop_proc(p)

def run_tests(tests):
    failed = 0
    for t in tests:
        try:
            t()
            print(t.__name__, "PASS")
        except Exception as e:
            failed += 1
            print(t.__name__, "FAIL", repr(e))
    print(f"{len(tests) - failed} passed, {failed} failed")
    sys.exit(1 if failed else 0)