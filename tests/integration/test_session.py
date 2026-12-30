import pathlib, sys, time
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
from harness import Kit, wait, run_tests

def with_kit(name, fn, **kw):
    k = Kit(name, **kw)
    try:
        k.wait_state("Active")
        fn(k)
    finally:
        k.close()

def sent(k, t):
    return [m for m in k.wire() if m.get("35") == t and m.get("49") == "GW"]

def got(k, t):
    return [m for m in k.wire() if m.get("35") == t and m.get("49") == "EXCH"]

def logon():
    with_kit("logon", lambda k: wait(lambda: sent(k, "A") and got(k, "A"), what="logons"))

def heartbeat():
    with_kit("heartbeat", lambda k: wait(lambda: sent(k, "0") and got(k, "0"), what="heartbeats"),
             gateway={"heartbtint": 2})

def testrequest():
    fault = {"id": "f1", "direction": "exch_to_gw", "match": {"msg_type": "0", "nth": 1}, "action": "blackhole"}
    with_kit("testrequest", lambda k: wait(lambda: sent(k, "1"), what="TestRequest"),
             gateway={"heartbtint": 2}, faults=[fault])

def logout():
    def check(k):
        assert k.ctl("logout")[0] == 0
        k.wait_state("Disconnected")
        assert sent(k, "5") and got(k, "5")
        time.sleep(3)
        assert k.status()["state"] == "Disconnected", "reconnected by itself"
        assert k.ctl("logon")[0] == 0
        k.wait_state("Active")
    with_kit("logout", check)

run_tests([logon, heartbeat, testrequest, logout])