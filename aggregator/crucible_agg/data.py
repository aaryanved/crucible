"""Loading per-scenario results from Postgres or engine JSON output."""

from __future__ import annotations

import json
import os


def dsn() -> str:
    return os.environ.get("CRUCIBLE_DB", "postgres:///crucible?sslmode=disable")


def load_run(run_id: str) -> dict[str, dict]:
    import psycopg

    with psycopg.connect(dsn()) as con:
        rows = con.execute(
            "select scenario_id, category, metrics, fingerprint, fault, trace_key from results where run_id = %s",
            (run_id,)).fetchall()
    return {sid: {"category": cat, "metrics": m, "fingerprint": fp, "fault": fault, "trace_key": tk}
            for sid, cat, m, fp, fault, tk in rows}


def run_meta(run_id: str) -> dict:
    import psycopg

    with psycopg.connect(dsn()) as con:
        r = con.execute("select id, suite, planner, config, label, created_at from runs where id = %s",
                        (run_id,)).fetchone()
    if not r:
        raise SystemExit(f"no run {run_id}")
    return {"id": r[0], "suite": r[1], "planner": r[2], "config": r[3], "label": r[4], "created_at": r[5].isoformat()}


def save_comparison(cid: str, a: str, b: str, report: dict) -> None:
    import psycopg

    with psycopg.connect(dsn()) as con:
        con.execute("insert into comparisons (id, run_a, run_b, report) values (%s, %s, %s, %s) "
                    "on conflict (id) do update set report = excluded.report, created_at = now()",
                    (cid, a, b, json.dumps(report)))


def load_jsonl(path: str) -> dict[str, dict]:
    out = {}
    with open(path) as f:
        for line in f:
            if not line.startswith("{"):
                continue
            r = json.loads(line)
            out[r["scenario_id"]] = {"category": r.get("category", ""), "metrics": r["metrics"],
                                     "fingerprint": r.get("fingerprint", ""), "fault": r.get("fault", ""),
                                     "trace_key": ""}
    return out
