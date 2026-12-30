import argparse, json, pathlib, sys, time, signal
HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "tests"))
from harness import Kit, wait, stop_proc

def matches(want, got):
    if isinstance(want, dict):
        return isinstance(got, dict) and all(k in got and matches(v, got[k]) for k, v in want.items())
    return want == got

def match_all(want, got):
    if not want:
        return not got
    return any(matches(want[0], g) and match_all(want[1:], got[:i] + got[i + 1:])
               for i, g in enumerate(got))

def execute(sc):
    k = Kit(sc["name"], gateway=sc.get("gateway"), faults=sc.get("faults", []))
    snapshot = None
    try:
        name = lambda ref: k.ids[int(ref[1:]) - 1]
        for op, *a in sc["steps"]:
            if op == "wait_state": k.wait_state(a[0])
            elif op == "new": k.new(a[0], a[2], a[1], a[3])
            elif op == "wait_order": k.wait_order(name(a[0]), a[1])
            elif op == "wait_event": wait(lambda: k.events(a[0]), 10, a[0])
            elif op == "cancel": assert k.ctl("cancel", name(a[0]))[0] == 0, "cancel refused"
            elif op == "sleep_s": time.sleep(a[0])
            elif op == "kill": stop_proc(k.gw, signal.SIGKILL)
            elif op == "delete": (k.dir / "gw" / a[0]).unlink()
            elif op == "start":
                (k.dir / "gw/status.json").unlink(missing_ok=True)
                k.start_gateway()
            elif op == "stop":
                time.sleep(1.2)
                snapshot = k.status()
                k.ctl("stop")
                k.gw.wait(10)
            else: raise AssertionError("unknown step " + op)
        snapshot = snapshot or k.status()
        log = k.dir / "faultproxy.jsonl"
        fired = {json.loads(x)["fault_id"] for x in log.read_text().splitlines()} if log.exists() else set()
        missing = {f["id"] for f in sc.get("faults", [])} - fired
        assert not missing, f"faults never fired: {missing}"

        exp = sc["expect"]
        alias = {cid: f"O{i + 1}" for i, cid in enumerate(k.ids)}
        for peer, key in ((False, "findings"), (True, "findings_with_peer_log")):
            code, found = k.doctor(peer)
            for f in found:
                if "orders" in f:
                    f["orders"] = [alias.get(x, x) for x in f["orders"]]
            assert code == exp["exit_code"], f"exit {code}, peer={peer}, {found}"
            assert match_all(exp.get(key, exp["findings"]), found), f"findings peer={peer}: {found}"
        states = {alias.get(o["cl_ord_id"], o["cl_ord_id"]): o["state"] for o in snapshot.get("orders", [])}
        assert states == exp["orders"], f"orders {states}"
        if "gateway_state" in exp:
            assert snapshot.get("state") == exp["gateway_state"], snapshot.get("state")
        return exp["exit_code"]
    except BaseException:
        print("  run dir:", k.dir)
        raise
    finally:
        k.close()

def main():
    p = argparse.ArgumentParser()
    p.add_argument("names", nargs="*")
    p.add_argument("--repeat", type=int, default=1)
    p.add_argument("--holdout-dir")
    p.add_argument("--keep", action="store_true")   # run dirs are always kept
    a = p.parse_args()
    folder = pathlib.Path(a.holdout_dir) if a.holdout_dir else HERE
    files = [folder / f"{n}.json" for n in a.names] or sorted(folder.glob("*.json"))
    passed = 0
    for f in files:
        sc, good, code = json.loads(f.read_text()), 0, None
        for _ in range(a.repeat):
            try:
                code = execute(sc)
                good += 1
            except Exception as e:
                print(" ", sc["name"], "error:", e)
        if a.repeat > 1:
            print(f"{sc['name']} {good}/{a.repeat}")
        else:
            print(f"{sc['name']} PASS exit={code}" if good else f"{sc['name']} FAIL")
        passed += good == a.repeat
    print(f"passed {passed}/{len(files)}")
    sys.exit(0 if files and passed == len(files) else 1)

main()