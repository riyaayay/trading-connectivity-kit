import pathlib, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
from harness import Kit, wait, run_tests

def faults(times):
    return [{"id": "f1", "direction": "exch_to_gw", "match": {"msg_type": "8", "nth": 1}, "action": "drop"},
            {"id": "f2", "direction": "exch_to_gw", "match": {"msg_type": "8", "poss_dup": True},
             "action": "drop", "times": times}]

def retry():
    k = Kit("retry", gateway={"resend_timeout_s": 1}, faults=faults(2))
    try:
        k.wait_state("Active")
        o = k.new()
        k.wait_order(o, "FILLED")
        k.wait_state("Active")
        assert len(k.events("resend_requested")) == 2
    finally:
        k.close()

def give_up():
    k = Kit("give_up", gateway={"resend_timeout_s": 1}, faults=faults(6))
    try:
        k.wait_state("Active")
        k.new()
        k.wait_state("Halted", 15)
        assert len(k.events("resend_requested")) == 3
        code, found = k.doctor()
        assert code == 2 and any(f["code"] == "RECOVERY_FAILED" for f in found), found
    finally:
        k.close()

run_tests([retry, give_up])