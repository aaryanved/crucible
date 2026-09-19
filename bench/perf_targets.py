"""Performance targets: measures each row of the README's target table.

    python bench/perf_targets.py

  IPC round trip        crucible-sim ipc-bench (20k calls), native and Linux image
  deadline resolution   crucible-sim deadline-bench, native and Linux image
  trace size            every scenario of synthetic-200 and nuplan-200 traced
  report API latency    crucible api against Postgres, 300 requests per endpoint
  worker memory         peak RSS of one engine process (one scenario at a time)
                        running nuplan-200, and of the PDM planner host
Throughput and suite latency come from bench/throughput.py and
bench/suite_latency.py; determinism from bench/determinism.py.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lib import IMAGE, ROOT, SIM, SUITES, log, machine, write_json  # noqa: E402

CRUCIBLE = os.path.join(ROOT, "bin", "crucible")


def jrun(cmd: list[str]) -> dict:
    return json.loads(subprocess.run(cmd, check=True, capture_output=True, text=True).stdout.strip().splitlines()[-1])


def pct(xs, q):
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(q * (len(xs) - 1)))]


def trace_sizes() -> dict:
    out = {}
    for suite in ("synthetic-200", "nuplan-200"):
        d = tempfile.mkdtemp()
        subprocess.run([SIM, "run", "--suite-dir", os.path.join(SUITES, suite), "--planner", "pdm", "--threads",
                        str(os.cpu_count() or 4), "--trace-dir", d], check=True, capture_output=True)
        kb = [os.path.getsize(os.path.join(d, f)) / 1024 for f in os.listdir(d)]
        out[suite] = {"n": len(kb), "p50_kb": pct(kb, 0.5), "p95_kb": pct(kb, 0.95), "max_kb": max(kb)}
        shutil.rmtree(d)
    return out


def api_latency() -> dict:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    traces = tempfile.mkdtemp()
    # A run with kept traces to query against.
    subprocess.run([CRUCIBLE, "run", "--suite", "synthetic-200", "--planner", "pdm", "--no-cache", "--trace-dir", traces,
                    "--trace-sample", "0.1"], cwd=ROOT, check=True, capture_output=True)
    api = subprocess.Popen([CRUCIBLE, "api", "--addr", f"127.0.0.1:{port}", "--trace-dir", traces], cwd=ROOT,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    base = f"http://127.0.0.1:{port}"
    try:
        for _ in range(50):
            try:
                urllib.request.urlopen(base + "/healthz", timeout=1)
                break
            except OSError:
                time.sleep(0.1)
        get = lambda p: json.loads(urllib.request.urlopen(base + p, timeout=10).read())
        run = get("/api/runs?limit=1")[0]
        results = get(f"/api/runs/{run['id']}/results")
        key = next(r["trace_key"] for r in results if r["trace_key"])
        comps = get("/api/comparisons")
        endpoints = {"runs": "/api/runs?limit=50", "run": f"/api/runs/{run['id']}",
                     "results (200 rows)": f"/api/runs/{run['id']}/results",
                     "trace (decoded)": f"/api/trace?key={os.path.basename(key)}"}
        if comps:
            endpoints["comparison report"] = f"/api/comparisons/{comps[0]['id']}"
        out = {}
        for name, path in endpoints.items():
            lat = []
            for _ in range(300):
                t0 = time.perf_counter()
                urllib.request.urlopen(base + path, timeout=10).read()
                lat.append((time.perf_counter() - t0) * 1000)
            out[name] = {"p50_ms": pct(lat, 0.5), "p95_ms": pct(lat, 0.95), "p99_ms": pct(lat, 0.99)}
        return out
    finally:
        api.terminate()
        api.wait()
        shutil.rmtree(traces)


def worker_rss() -> dict:
    tasks = "\n".join(json.dumps({"task_id": f"t{i}", "pack": os.path.join(SUITES, "nuplan-200", f), "planner": "pdm"})
                      for i, f in enumerate(sorted(os.listdir(os.path.join(SUITES, "nuplan-200"))))
                      if f.endswith(".crsc"))
    p = subprocess.run(["/usr/bin/time", "-l", SIM, "serve"], input=tasks, capture_output=True, text=True)
    m = re.search(r"(\d+)\s+maximum resident set size", p.stderr)
    engine = int(m.group(1)) if m else None
    # Planner host peak, reported by the engine in process isolation.
    hosts = [json.loads(l)["planner_mem_high_water"] for l in subprocess.run(
        [SIM, "run", "--suite-dir", os.path.join(SUITES, "nuplan-200"), "--planner", "pdm", "--isolation", "process",
         "--json", "--threads", "4"], capture_output=True, text=True).stdout.splitlines() if l.startswith("{")]
    return {"engine_max_rss_mb": engine / 2**20 if engine else None, "planner_host_max_rss_mb": max(hosts) / 2**20,
            "scenarios": len(hosts)}


def main() -> None:
    res = {"host": machine()}
    log("ipc")
    res["ipc_native"] = jrun([SIM, "ipc-bench", "--calls", "20000"])
    res["ipc_linux"] = jrun(["docker", "run", "--rm", IMAGE, "ipc-bench", "--calls", "20000"])
    log("deadline")
    res["deadline_native"] = jrun([SIM, "deadline-bench", "--calls", "300"])
    res["deadline_linux"] = jrun(["docker", "run", "--rm", IMAGE, "deadline-bench", "--calls", "300"])
    log("traces")
    res["trace_size"] = trace_sizes()
    log("api")
    res["api"] = api_latency()
    log("rss")
    res["memory"] = worker_rss()
    write_json("perf_targets.json", res)
    log(json.dumps(res, indent=1))


if __name__ == "__main__":
    main()
