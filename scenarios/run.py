#!/usr/bin/env python3
"""Scenario runner and finding matcher (M2 skeleton; scenarios arrive in M3+)."""
import argparse
import datetime
import json
import os
import shutil
import socket
import subprocess
import sys
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class Exit3Parser(argparse.ArgumentParser):
    def error(self, message):
        sys.stderr.write(f"run.py error: {message}\n")
        raise SystemExit(3)


def make_run_dir(name: str) -> str:
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%S%f")
    run_dir = os.path.join(REPO_ROOT, "runs", f"{stamp}-{name}")
    for sub in ("gw", "exch/store", "exch/log", "feed"):
        os.makedirs(os.path.join(run_dir, sub), exist_ok=True)
    return run_dir


def render_acceptor_cfg(run_dir: str, port: int = 9880) -> str:
    now = datetime.datetime.now(datetime.timezone.utc)
    st = (now - datetime.timedelta(hours=2)).strftime("%H:%M:%S")
    et = (now - datetime.timedelta(hours=2, seconds=1)).strftime("%H:%M:%S")
    tmpl_path = os.path.join(REPO_ROOT, "sim", "acceptor.cfg.template")
    with open(tmpl_path, "r", encoding="utf-8") as f:
        cfg = f.read()
    cfg = (cfg.replace("{now_utc_minus_2h}", st)
              .replace("{now_utc_minus_2h_minus_1s}", et)
              .replace("{run_dir}", run_dir)
              .replace("{repo}", REPO_ROOT))
    if port != 9880:
        cfg = cfg.replace("SocketAcceptPort=9880", f"SocketAcceptPort={port}")
    out_path = os.path.join(run_dir, "acceptor.cfg")
    with open(out_path, "w", encoding="utf-8") as f:
        f.write(cfg)
    return out_path


def wait_port(host: str, port: int, timeout_s: float = 10.0) -> bool:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            with socket.create_connection((host, port), timeout=0.2):
                return True
        except OSError:
            time.sleep(0.05)
    return False


def match_findings(expected_list: list, actual_list: list, order_map: dict):
    """Exact match: none missing, none extra; compare only fields listed in expected."""
    if len(expected_list) != len(actual_list):
        return False, f"expected {len(expected_list)} findings, got {len(actual_list)}"
    used = [False] * len(actual_list)
    for exp in expected_list:
        matched_idx = None
        for idx, act in enumerate(actual_list):
            if used[idx]:
                continue
            ok = True
            for k, v in exp.items():
                av = act.get(k)
                if k == "orders":
                    av = [order_map.get(cid, cid) for cid in (av or [])]
                if av != v:
                    ok = False
                    break
            if ok:
                matched_idx = idx
                break
        if matched_idx is None:
            return False, f"missing expected finding: {exp} in {actual_list}"
        used[matched_idx] = True
    return True, ""


def run_scenario(path: str, keep: bool = False) -> tuple:
    with open(path, "r", encoding="utf-8") as f:
        sc = json.load(f)
    name = sc["name"]
    run_dir = make_run_dir(name)
    procs = []
    try:
        cfg_path = render_acceptor_cfg(run_dir)
        faults_path = os.path.join(run_dir, "faults.json")
        with open(faults_path, "w", encoding="utf-8") as f:
            json.dump({"faults": sc.get("faults", [])}, f)

        gw_conf_src = os.path.join(REPO_ROOT, "config", "gateway.conf")
        gw_conf_dst = os.path.join(run_dir, "gateway.conf")
        shutil.copyfile(gw_conf_src, gw_conf_dst)

        sim = subprocess.Popen(
            [os.path.join(REPO_ROOT, "build", "sim_exchange"), cfg_path],
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
        )
        procs.append(sim)
        if not wait_port("127.0.0.1", 9880, 10.0):
            return False, f"{name} FAIL sim_exchange did not start"

        proxy = subprocess.Popen(
            [sys.executable, os.path.join(REPO_ROOT, "tools", "faultproxy.py"),
             "--listen", "127.0.0.1:9878", "--upstream", "127.0.0.1:9880",
             "--faults", faults_path, "--run-dir", run_dir],
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
        )
        procs.append(proxy)
        if not wait_port("127.0.0.1", 9878, 10.0):
            return False, f"{name} FAIL faultproxy did not start"

        gw_opts = sc.get("gateway", {})
        gw_cmd = [
            os.path.join(REPO_ROOT, "build", "gateway"),
            "--config", gw_conf_dst,
            "--run-dir", run_dir,
        ]
        flag_map = {
            "port": "--port",
            "heartbtint": "--heartbtint",
            "stale_after_s": "--stale-after",
            "cancel_stale_after_s": "--cancel-stale-after",
            "resend_timeout_s": "--resend-timeout",
            "resend_retries": "--resend-retries",
        }
        for key, flag in flag_map.items():
            if key in gw_opts:
                gw_cmd += [flag, str(gw_opts[key])]

        gw = subprocess.Popen(gw_cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        procs.append(gw)

        def gwctl(*args):
            r = subprocess.run(
                [sys.executable, os.path.join(REPO_ROOT, "tools", "gwctl.py"),
                 "--run-dir", run_dir, *args],
                capture_output=True, text=True, timeout=5.0,
            )
            return r.returncode, r.stdout.strip()

        def wait_state(target, timeout_s=10.0):
            deadline = time.monotonic() + timeout_s
            status_path = os.path.join(run_dir, "gw", "status.json")
            while time.monotonic() < deadline:
                if os.path.exists(status_path):
                    try:
                        with open(status_path, "r", encoding="utf-8") as f:
                            st = json.load(f)
                        if st.get("state") == target:
                            return True
                    except Exception:
                        pass
                time.sleep(0.05)
            return False

        for step in sc.get("steps", []):
            op = step[0]
            if op == "wait_state":
                if not wait_state(step[1]):
                    return False, f"{name} FAIL wait_state {step[1]} timed out"
            elif op == "sleep_s":
                time.sleep(float(step[1]))
            elif op == "stop":
                gwctl("stop")
                gw.wait(timeout=10.0)
            else:
                return False, f"{name} FAIL unsupported step in M2: {op}"

        doc = subprocess.run(
            [sys.executable, os.path.join(REPO_ROOT, "tools", "doctor.py"),
             "--run-dir", run_dir, "--json"],
            capture_output=True, text=True, timeout=10.0,
        )
        report = json.loads(doc.stdout)
        with open(os.path.join(run_dir, "doctor.json"), "w", encoding="utf-8") as f:
            json.dump(report, f, indent=2)

        exp = sc.get("expect", {})
        if "exit_code" in exp and doc.returncode != exp["exit_code"]:
            return False, f"{name} FAIL exit_code expected {exp['exit_code']} got {doc.returncode}"
        if "findings" in exp:
            ok, msg = match_findings(exp["findings"], report.get("findings", []), {})
            if not ok:
                return False, f"{name} FAIL {msg}"
        return True, f"{name} PASS exit={doc.returncode}"
    finally:
        for p in reversed(procs):
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=3.0)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
        if not keep:
            shutil.rmtree(run_dir, ignore_errors=True)


def main(argv=None) -> int:
    parser = Exit3Parser(description="Run trading-connectivity-kit scenarios.")
    parser.add_argument("scenarios", nargs="*", help="Scenario names like F00 F01")
    parser.add_argument("--repeat", type=int, default=1)
    parser.add_argument("--holdout-dir", default=None)
    parser.add_argument("--keep", action="store_true")
    args = parser.parse_args(argv)

    if args.holdout_dir is not None:
        base_dir = args.holdout_dir
    else:
        base_dir = os.path.join(REPO_ROOT, "scenarios")

    paths = []
    if args.scenarios:
        for s in args.scenarios:
            p = os.path.join(base_dir, f"{s}.json")
            if not os.path.exists(p):
                raise RuntimeError(f"scenario not found: {p}")
            paths.append(p)
    else:
        for fn in sorted(os.listdir(base_dir)):
            if fn.endswith(".json") and fn.startswith("F"):
                paths.append(os.path.join(base_dir, fn))

    if not paths:
        print("No scenarios found.")
        return 0

    total_pass = 0
    total_run = 0
    for path in paths:
        passed = 0
        last_msg = ""
        for _ in range(args.repeat):
            ok, msg = run_scenario(path, keep=args.keep)
            total_run += 1
            last_msg = msg
            if ok:
                passed += 1
                total_pass += 1
        if args.repeat == 1:
            print(last_msg)
        else:
            name = os.path.splitext(os.path.basename(path))[0]
            print(f"{name} {passed}/{args.repeat}")

    if args.repeat == 1:
        print(f"passed {total_pass}/{total_run}")
    return 0 if total_pass == total_run else 1


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit:
        raise
    except Exception as exc:
        sys.stderr.write(f"run.py error: {exc}\n")
        raise SystemExit(3)
