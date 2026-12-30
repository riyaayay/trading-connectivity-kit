import pathlib, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
from harness import Kit, run_tests

def race(symbol, final, cum):
    k = Kit("race-" + symbol)
    try:
        k.wait_state("Active")
        o = k.new(symbol, 500)
        k.wait_order(o, "NEW")
        assert k.ctl("cancel", o)[0] == 0
        k.wait_order(o, final)
        assert k.order(o)["cum_qty"] == cum, k.order(o)
    finally:
        k.close()

def racep():
    race("RACEP", "CANCELED", 100)

def racef():
    race("RACEF", "FILLED", 500)

run_tests([racep, racef])