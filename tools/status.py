#!/usr/bin/env python3
"""Read-only HTTP status page for a trading-connectivity-kit run directory."""
import argparse
import csv
import html
import http.server
import json
import os
import sys

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import doctor  # noqa: E402


class Exit3Parser(argparse.ArgumentParser):
    def error(self, message):
        sys.stderr.write(f"status error: {message}\n")
        raise SystemExit(3)


def esc(value) -> str:
    if value is None:
        return ""
    return html.escape(str(value), quote=True)


def load_json_file(path: str):
    if not os.path.exists(path):
        return None, None
    try:
        with open(path, "r", encoding="utf-8") as f:
            return json.load(f), None
    except Exception as exc:
        return None, str(exc)


def load_book_csv(path: str):
    if not os.path.exists(path):
        return None, None
    try:
        with open(path, "r", encoding="utf-8", newline="") as f:
            return list(csv.DictReader(f)), None
    except Exception as exc:
        return None, str(exc)


def render_kv_table(pairs) -> str:
    rows = []
    for k, v in pairs:
        rows.append(f"<tr><th>{esc(k)}</th><td>{esc(v)}</td></tr>")
    return "<table>" + "".join(rows) + "</table>"


def render_gateway_section(gw_status, gw_err) -> str:
    if gw_err:
        return f"<section><h2>FIX Gateway</h2><p class='err'>Error reading gw/status.json: {esc(gw_err)}</p></section>"
    if gw_status is None:
        return "<section><h2>FIX Gateway</h2><p class='muted'>Not available (no gw/status.json).</p></section>"

    state = gw_status.get("state", "UNKNOWN")
    meta = render_kv_table([
        ("state", state),
        ("next_out", gw_status.get("next_out", "")),
        ("next_in", gw_status.get("next_in", "")),
        ("last_error", gw_status.get("last_error") if gw_status.get("last_error") is not None else "none"),
        ("ts", gw_status.get("ts", "")),
    ])

    orders = gw_status.get("orders") or []
    if orders:
        header = (
            "<tr><th>cl_ord_id</th><th>symbol</th><th>side</th>"
            "<th>qty</th><th>price</th><th>state</th><th>cum_qty</th><th>leaves_qty</th></tr>"
        )
        body_rows = []
        for o in orders:
            body_rows.append(
                "<tr>"
                f"<td>{esc(o.get('cl_ord_id', ''))}</td>"
                f"<td>{esc(o.get('symbol', ''))}</td>"
                f"<td>{esc(o.get('side', ''))}</td>"
                f"<td>{esc(o.get('qty', ''))}</td>"
                f"<td>{esc(o.get('price', ''))}</td>"
                f"<td>{esc(o.get('state', ''))}</td>"
                f"<td>{esc(o.get('cum_qty', ''))}</td>"
                f"<td>{esc(o.get('leaves_qty', ''))}</td>"
                "</tr>"
            )
        orders_html = "<h3>Orders</h3><table>" + header + "".join(body_rows) + "</table>"
    else:
        orders_html = "<h3>Orders</h3><p class='muted'>No orders.</p>"

    return (
        "<section><h2>FIX Gateway</h2>"
        f"<p>Session state: <span class='badge state-{esc(str(state).lower())}'>{esc(state)}</span></p>"
        f"{meta}{orders_html}</section>"
    )


def render_feed_section(feed_status, feed_err, book_rows, book_err) -> str:
    parts = ["<section><h2>Market Data Feed</h2>"]
    if feed_err:
        parts.append(f"<p class='err'>Error reading feed/status.json: {esc(feed_err)}</p>")
    elif feed_status is None:
        parts.append("<p class='muted'>Not available (no feed/status.json).</p>")
    else:
        state = feed_status.get("state", "UNKNOWN")
        parts.append(f"<p>Feed state: <span class='badge state-{esc(str(state).lower())}'>{esc(state)}</span></p>")
        parts.append(render_kv_table([
            ("state", state),
            ("session", feed_status.get("session", "")),
            ("next_seq", feed_status.get("next_seq", "")),
            ("buffered", feed_status.get("buffered", "")),
            ("requests_sent", feed_status.get("requests_sent", "")),
            ("duplicate_packets", feed_status.get("duplicate_packets", "")),
            ("reorders_healed", feed_status.get("reorders_healed", "")),
            ("unknown_refs", feed_status.get("unknown_refs", "")),
            ("rx_dropped", feed_status.get("rx_dropped", "")),
            ("rcvbuf_effective", feed_status.get("rcvbuf_effective", "")),
            ("ts", feed_status.get("ts", "")),
        ]))

    parts.append("<h3>Top of Book</h3>")
    if book_err:
        parts.append(f"<p class='err'>Error reading feed/book.csv: {esc(book_err)}</p>")
    elif book_rows is None:
        parts.append("<p class='muted'>Not available (no feed/book.csv).</p>")
    elif not book_rows:
        parts.append("<p class='muted'>Book is empty.</p>")
    else:
        header = (
            "<tr><th>symbol</th><th>bid_px</th><th>bid_qty</th>"
            "<th>ask_px</th><th>ask_qty</th><th>state</th><th>last_seq</th></tr>"
        )
        rows = []
        for r in book_rows:
            rows.append(
                "<tr>"
                f"<td>{esc(r.get('symbol', ''))}</td>"
                f"<td>{esc(r.get('bid_px', ''))}</td>"
                f"<td>{esc(r.get('bid_qty', ''))}</td>"
                f"<td>{esc(r.get('ask_px', ''))}</td>"
                f"<td>{esc(r.get('ask_qty', ''))}</td>"
                f"<td>{esc(r.get('state', ''))}</td>"
                f"<td>{esc(r.get('last_seq', ''))}</td>"
                "</tr>"
            )
        parts.append("<table>" + header + "".join(rows) + "</table>")

    parts.append("</section>")
    return "".join(parts)


def render_findings_section(run_dir: str) -> str:
    try:
        report = doctor.diagnose(run_dir)
    except Exception as exc:
        return f"<section><h2>Doctor Findings</h2><p class='muted'>Unavailable: {esc(exc)}</p></section>"

    findings = report.get("findings") or []
    exit_code = report.get("exit_code", 0)
    if not findings:
        return (
            "<section><h2>Doctor Findings</h2>"
            f"<p>No findings (exit {esc(exit_code)}).</p></section>"
        )

    header = (
        "<tr><th>severity</th><th>code</th><th>direction</th>"
        "<th>seq</th><th>cause / confidence</th><th>orders</th>"
        "<th>evidence</th><th>next step</th><th>details</th></tr>"
    )
    rows = []
    for f in findings:
        sf = f.get("seq_first")
        sl = f.get("seq_last")
        if sf is None:
            seq_txt = ""
        elif sl is not None and sl != sf:
            seq_txt = f"{sf}..{sl}"
        else:
            seq_txt = str(sf)
        orders_txt = ", ".join(str(x) for x in (f.get("orders") or []))
        evidence_txt = ", ".join(str(x) for x in (f.get("evidence") or []))
        details = f.get("details") or {}
        details_txt = json.dumps(details, sort_keys=True) if details else ""
        sev = f.get("severity", "")
        rows.append(
            "<tr>"
            f"<td class='sev-{esc(str(sev).lower())}'>{esc(str(sev).upper())}</td>"
            f"<td>{esc(f.get('code', ''))}</td>"
            f"<td>{esc(f.get('direction', ''))}</td>"
            f"<td>{esc(seq_txt)}</td>"
            f"<td>{esc(f.get('cause', ''))} ({esc(f.get('confidence', ''))})</td>"
            f"<td>{esc(orders_txt)}</td>"
            f"<td>{esc(evidence_txt)}</td>"
            f"<td>{esc(f.get('next_step', ''))}</td>"
            f"<td><code>{esc(details_txt)}</code></td>"
            "</tr>"
        )
    return (
        "<section><h2>Doctor Findings</h2>"
        f"<p>Highest severity exit code: <strong>{esc(exit_code)}</strong></p>"
        "<table>" + header + "".join(rows) + "</table></section>"
    )


def render_page(run_dir: str) -> bytes:
    gw_status, gw_err = load_json_file(os.path.join(run_dir, "gw", "status.json"))
    feed_status, feed_err = load_json_file(os.path.join(run_dir, "feed", "status.json"))
    book_rows, book_err = load_book_csv(os.path.join(run_dir, "feed", "book.csv"))

    doc = (
        "<!DOCTYPE html>"
        "<html lang='en'>"
        "<head>"
        "<meta charset='utf-8'>"
        "<meta http-equiv='refresh' content='2'>"
        "<title>Trading Connectivity Kit Status</title>"
        "<style>"
        "body{font-family:system-ui,-apple-system,sans-serif;margin:1.5rem;background:#f7f8fa;color:#1b1f24;}"
        "h1{margin:0 0 .25rem 0;font-size:1.35rem;}"
        "h2{margin:0 0 .5rem 0;font-size:1.1rem;border-bottom:1px solid #d0d7de;padding-bottom:.25rem;}"
        "h3{margin:1rem 0 .4rem 0;font-size:.95rem;}"
        "section{background:#fff;border:1px solid #d0d7de;border-radius:6px;padding:1rem;margin-top:1rem;}"
        "table{border-collapse:collapse;width:100%;font-size:.9rem;margin-top:.4rem;}"
        "th,td{border:1px solid #d0d7de;padding:.35rem .5rem;text-align:left;vertical-align:top;}"
        "th{background:#f0f3f6;font-weight:600;}"
        ".muted{color:#57606a;}"
        ".err{color:#cf222e;}"
        ".badge{display:inline-block;padding:.1rem .45rem;border-radius:4px;font-weight:600;background:#eaeef2;}"
        ".state-active,.state-live{background:#dafbe1;color:#116329;}"
        ".state-stale,.state-waiting,.state-recovering{background:#fff8c5;color:#7d4e00;}"
        ".state-broken,.state-halted,.state-disconnected{background:#ffebe9;color:#a40e26;}"
        ".sev-action{color:#a40e26;font-weight:700;}"
        ".sev-warn{color:#7d4e00;font-weight:700;}"
        ".sev-info{color:#0969da;font-weight:700;}"
        "code{font-size:.82rem;word-break:break-word;}"
        "</style>"
        "</head>"
        "<body>"
        "<h1>Trading Connectivity Kit Status</h1>"
        f"<p class='muted'>Read-only view for <code>{esc(run_dir)}</code> (auto-refreshes every 2 s).</p>"
        f"{render_gateway_section(gw_status, gw_err)}"
        f"{render_feed_section(feed_status, feed_err, book_rows, book_err)}"
        f"{render_findings_section(run_dir)}"
        "</body></html>"
    )
    return doc.encode("utf-8")


def make_handler(run_dir: str):
    class StatusHandler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path not in ("/", "/index.html"):
                self.send_response(404)
                self.send_header("Content-Type", "text/plain; charset=utf-8")
                self.end_headers()
                self.wfile.write(b"Not Found\n")
                return
            body = render_page(run_dir)
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, format, *args):
            return

    return StatusHandler


class LocalServer(http.server.ThreadingHTTPServer):
    allow_reuse_address = True


def main(argv=None) -> int:
    parser = Exit3Parser(description="Serve a read-only HTML status page for a run directory.")
    parser.add_argument("--run-dir", required=True)
    parser.add_argument("--port", type=int, default=8000)
    args = parser.parse_args(argv)

    if not os.path.isdir(args.run_dir):
        sys.stderr.write(f"status error: run directory does not exist: {args.run_dir}\n")
        return 3
    if not (1 <= args.port <= 65535):
        sys.stderr.write(f"status error: invalid port: {args.port}\n")
        return 3

    server = LocalServer(("127.0.0.1", args.port), make_handler(args.run_dir))
    sys.stderr.write(f"status serving {args.run_dir} on http://127.0.0.1:{args.port}/\n")
    sys.stderr.flush()
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit:
        raise
    except Exception as exc:
        sys.stderr.write(f"status error: {exc}\n")
        raise SystemExit(3)
