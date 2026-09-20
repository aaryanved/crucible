"""Build the static demo dataset served by the web app (web/public/data).

    python bench/export_demo.py --suite nuplan-200 --a pdm --b SPEC --title "..." [--top 24]

Each run writes one comparison under its own --id and adds it to
data/reports.json, the index the app offers in its report switcher; other
comparisons already exported are left alone.

Everything is produced by running the system: both planners over the suite
(crucible-sim, natively or in the Linux engine image with --docker when CPU
quotas are involved), with every trace recorded in the same run as the
metrics; the paired statistics (crucible_agg); and the traces of the most
divergent scenarios on both sides, decoded to replay JSON.
"""

from __future__ import annotations

import argparse
import datetime
import glob
import json
import os
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lib import IMAGE, ROOT, SIM, SUITES, log  # noqa: E402

sys.path.insert(0, os.path.join(ROOT, "aggregator"))
from crucible_agg.compare import compare  # noqa: E402

CRUCIBLE = os.path.join(ROOT, "bin", "crucible")
OUT = os.path.join(ROOT, "web", "public", "data")


def run(suite: str, spec: str, extra: list[str], trace_dir: str, docker: bool) -> dict[str, dict]:
    """Run the suite once, recording every trace in the same run as the
    metrics, so the replay and the statistics cannot disagree."""
    os.makedirs(trace_dir, exist_ok=True)
    if docker:
        # cgroup CPU quotas need the Linux engine image.
        cmd = ["docker", "run", "--rm", "--privileged", "--cgroupns=private", "-v", f"{suite}:/suite:ro",
               "-v", f"{trace_dir}:/traces", IMAGE, "run", "--suite-dir", "/suite", "--trace-dir", "/traces",
               "--threads", "8"]
    else:
        cmd = [SIM, "run", "--suite-dir", suite, "--trace-dir", trace_dir, "--threads", str(os.cpu_count() or 4)]
    p = subprocess.run([*cmd, "--planner", spec, "--json", *extra], check=True, capture_output=True, text=True)
    rows = [json.loads(l) for l in p.stdout.splitlines() if l.startswith("{")]
    return {r["scenario_id"]: {"metrics": r["metrics"], "category": "", "fault": r["fault"],
                               "fingerprint": r["fingerprint"], "latency_ticks": r["latency_ticks"]} for r in rows}


def category(pack: str) -> str:
    out = subprocess.run([SIM, "info", "--scenario", pack], check=True, capture_output=True, text=True).stdout
    return out.split("category=")[1].split()[0]


def write_summary(rep: dict, rid: str) -> None:
    """The committed record of a published comparison (bench/out/comparison_<id>.json)."""
    keep = {k: rep.get(k) for k in ("title", "suite", "planner_a", "planner_b", "spec_a", "spec_b", "run_args",
                                    "generated_at", "n_pairs", "verdict", "resamples", "fdr", "metrics", "sprt")}
    keep["worst"] = [{k: s[k] for k in ("scenario_id", "category", "score")} for s in rep["scenarios"][:10]]
    with open(os.path.join(ROOT, "bench", "out", f"comparison_{rid}.json"), "w") as f:
        json.dump(keep, f, indent=1)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--suite", default="nuplan-200")
    ap.add_argument("--id", default="flagship", help="comparison id: data/<id>.json, traces under data/traces/<id>")
    ap.add_argument("--a", default="pdm")
    ap.add_argument("--b", required=True)
    ap.add_argument("--label-a", default="")
    ap.add_argument("--label-b", default="")
    ap.add_argument("--title", default="")
    ap.add_argument("--run-args", default="", help="extra crucible-sim run args for both sides")
    ap.add_argument("--top", type=int, default=24)
    ap.add_argument("--improved", type=int, default=6)
    ap.add_argument("--docker", action="store_true", help="run in the Linux engine image (needed for CPU quotas)")
    ap.add_argument("--record", action="store_true", help="also update bench/out/flagship.json (the published demo)")
    args = ap.parse_args()

    suite = os.path.join(SUITES, args.suite)
    extra = args.run_args.split()
    tmp = tempfile.mkdtemp(dir=os.path.join(ROOT, "data"))  # under $HOME so the container can mount it
    log("running A", args.a)
    ra = run(suite, args.a, extra, os.path.join(tmp, "a"), args.docker)
    log("running B", args.b)
    rb = run(suite, args.b, extra, os.path.join(tmp, "b"), args.docker)
    for sid in ra:
        cat = category(os.path.join(suite, sid + ".crsc"))
        ra[sid]["category"] = cat
        if sid in rb:
            rb[sid]["category"] = cat
    rep = compare(ra, rb, resamples=10_000)

    trace_dir = os.path.join(OUT, "traces", args.id)
    if os.path.exists(trace_dir):
        shutil.rmtree(trace_dir)
    os.makedirs(trace_dir, exist_ok=True)
    worst = [s for s in rep["scenarios"] if s["score"] > 0][: args.top]
    best = [s for s in reversed(rep["scenarios"]) if s["score"] < 0][: args.improved]
    for s in worst + best:
        sid = s["scenario_id"]
        for side in ("a", "b"):
            raw = os.path.join(tmp, side, f"{sid}.crtr.zst")
            subprocess.run([CRUCIBLE, "trace-json", raw, os.path.join(trace_dir, f"{side}-{sid}.json")], check=True)
            s[f"trace_{side}"] = f"traces/{args.id}/{side}-{sid}.json"
        s["latency_a"] = ra[sid]["latency_ticks"]
        s["latency_b"] = rb[sid]["latency_ticks"]
    shutil.rmtree(tmp)
    # Only scenarios with traces keep a trace link.
    for s in rep["scenarios"]:
        s.setdefault("trace_a", "")
        s.setdefault("trace_b", "")
    rep["id"] = args.id
    rep["title"] = args.title
    rep["suite"] = args.suite
    rep["planner_a"] = args.label_a or args.a
    rep["planner_b"] = args.label_b or args.b
    rep["spec_a"] = args.a
    rep["spec_b"] = args.b
    rep["run_args"] = args.run_args
    rep["generated_at"] = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d %H:%M UTC")
    with open(os.path.join(OUT, f"{args.id}.json"), "w") as f:
        json.dump(rep, f, separators=(",", ":"))

    # The index the app reads: this comparison, plus any exported earlier.
    index_path = os.path.join(OUT, "reports.json")
    index = json.load(open(index_path)) if os.path.exists(index_path) else []
    index = [r for r in index if r["id"] != args.id and os.path.exists(os.path.join(OUT, r["id"] + ".json"))]
    index.append({k: rep[k] for k in ("id", "title", "suite", "planner_a", "planner_b", "n_pairs", "verdict",
                                      "generated_at")})
    index.sort(key=lambda r: r["id"] != "flagship")  # the flagship comparison opens first
    with open(index_path, "w") as f:
        json.dump(index, f, indent=1)

    if args.record:
        write_summary(rep, args.id)

    sweeps = {}
    for p in glob.glob(os.path.join(ROOT, "bench", "out", "budget_sweep_*.json")):
        sweeps[os.path.basename(p)[len("budget_sweep_"):-5]] = json.load(open(p))
    with open(os.path.join(OUT, "sweep.json"), "w") as f:
        json.dump(sweeps, f, separators=(",", ":"))
    log(f"wrote {OUT}: {len(worst)} regressed + {len(best)} improved scenarios with traces")


if __name__ == "__main__":
    main()
