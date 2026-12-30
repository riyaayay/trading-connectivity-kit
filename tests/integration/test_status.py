import json, pathlib, subprocess, sys, urllib.request
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
from harness import ROOT, make_run_dir, run_tests, stop_proc, wait, listening

def page():
    d = make_run_dir("status"); (d / "feed").mkdir()
    (d / "gw/status.json").write_text(json.dumps({"component": "gateway", "state": "Active", "next_out": 4,
        "next_in": 4, "orders": [], "last_error": None}))
    (d / "feed/status.json").write_text(json.dumps({"component": "feed", "state": "LIVE", "next_seq": 19}))
    (d / "feed/book.csv").write_text("symbol,bid_px,bid_qty,ask_px,ask_qty,state,last_seq\n"
                                     "<script>x,10.0200,100,10.0500,150,LIVE,18\n")
    p = subprocess.Popen([sys.executable, str(ROOT / "tools/status.py"), "--run-dir", str(d), "--port", "8000"])
    try:
        wait(lambda: listening(8000), what="status page")
        html = urllib.request.urlopen("http://127.0.0.1:8000", timeout=10).read().decode()
        for text in ("Active", "LIVE", "19", "10.0200", "&lt;script&gt;x"):
            assert text in html, "missing " + text
        low = html.lower()
        assert "<script>x" not in low and "<button" not in low and "<form" not in low
        assert "refresh" in low or "setinterval" in low
        local = [l.split()[1] for l in open("/proc/net/tcp").read().splitlines()[1:] if l.split()[3] == "0A"]
        assert "0100007F:1F40" in local, "must listen on 127.0.0.1 only"
    finally:
        stop_proc(p)

run_tests([page])