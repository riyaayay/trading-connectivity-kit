import pathlib, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
from harness import Kit, wait, run_tests, start_sim, stop_proc

def crash_after_journal():
    k = Kit("crash", env={"GW_CRASH_AFTER_JOURNAL": "2"})
    try:
        k.wait_state("Active")
        k.ctl("new", "ACME", "BUY", 50, "10.0000")
        k.gw.wait(10)
        assert k.gw.returncode == -9, k.gw.returncode
        (k.dir / "gw/status.json").unlink()
        k.start_gateway()
        wait(lambda: [o["state"] for o in k.status().get("orders", [])] == ["FILLED"], what="one fill")
        fills = [m for m in k.wire(k.peer_log()) if m.get("35") == "8" and m.get("150") == "F"]
        assert len({m["17"] for m in fills}) == 1, fills
    finally:
        k.close()

def acked_not_replayed():
    k = Kit("acked")
    try:
        k.wait_state("Active")
        o = k.new()
        k.wait_order(o, "FILLED")
        stop_proc(k.sim)
        f = next((k.dir / "exch/store").glob("*.seqnums"))
        sender = int(f.read_text().split(":")[0])
        f.write_text("%010d : %010d" % (sender, 1))
        k.sim = start_sim(k.dir)
        wait(lambda: k.events("resend_skipped_acknowledged"), 40, "resend skipped")
        k.wait_state("Active", 20)
        assert k.order(o)["state"] == "FILLED"
        assert not [m for m in k.wire() if m.get("35") == "D" and m.get("43") == "Y"]
    finally:
        k.close()

def reset_seq():
    k = Kit("reset")
    try:
        k.wait_state("Active")
        k.wait_order(k.new(), "FILLED")
        k.ctl("stop")
        k.gw.wait(10)
        (k.dir / "gw/status.json").unlink()
        k.start_gateway(extra=["--reset-seq"])
        k.wait_state("Active")
        mine = [m for m in k.wire() if m.get("35") == "A" and m.get("49") == "GW"][-1]
        theirs = [m for m in k.wire() if m.get("35") == "A" and m.get("49") == "EXCH"][-1]
        assert mine["34"] == "1" and mine.get("141") == "Y" and theirs["34"] == "1", (mine, theirs)
    finally:
        k.close()

run_tests([crash_after_journal, acked_not_replayed, reset_seq])