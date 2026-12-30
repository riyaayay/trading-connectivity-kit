import pathlib, sys, time
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
from harness import Kit, wait, run_tests

def drop(i, t, **kw):
    return {"id": i, "direction": "gw_to_exch", "match": {"msg_type": t, "nth": 1}, "action": "drop", **kw}

def lost_cancel(name, limit, check):
    k = Kit(name, gateway={"cancel_stale_after_s": limit}, faults=[drop("f1", "F")])
    try:
        k.wait_state("Active")
        o = k.new(qty=500)
        k.wait_order(o, "NEW")
        assert k.ctl("cancel", o)[0] == 0
        time.sleep(3)
        k.new()
        check(k, o)
    finally:
        k.close()

def stale_cancel():
    def check(k, o):
        wait(lambda: k.events("cancel_not_delivered"), what="event")
        k.wait_order(o, "NEW")
        code, found = k.doctor()
        assert code == 2 and any(f["code"] == "CANCEL_NOT_DELIVERED" for f in found), found
    lost_cancel("stale_cancel", 2, check)

def cancel_replayed():
    lost_cancel("cancel_replayed", 0, lambda k, o: k.wait_order(o, "CANCELED"))

def split_gapfill():
    k = Kit("split", gateway={"heartbtint": 5, "stale_after_s": 2},
            faults=[drop("f1", "D"), drop("f2", "0")])
    try:
        k.wait_state("Active")
        o = k.new()
        wait(lambda: k.events("order_not_delivered"), 20, "stale order")
        k.wait_order(o, "NOT_DELIVERED")
        time.sleep(1)
        resets = [m for m in k.wire() if m.get("35") == "4" and m.get("49") == "GW"]
        assert len(resets) == 1 and resets[0]["34"] == "2" and int(resets[0]["36"]) >= 4, resets
    finally:
        k.close()

run_tests([stale_cancel, cancel_replayed, split_gapfill])