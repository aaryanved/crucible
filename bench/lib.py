"""Shared helpers for the benchmark scripts.

Every benchmark produces its numbers by running the system: either the
native `crucible-sim` binary or the engine inside the Linux image (needed
for cgroup CPU quotas). Nothing here fabricates or interpolates results.
"""

from __future__ import annotations

import json
import os
import platform
import statistics
import subprocess
import sys
from dataclasses import dataclass

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SIM = os.path.join(ROOT, "build", "bin", "crucible-sim")
SUITES = os.path.join(ROOT, "data", "suites")
OUT = os.path.join(ROOT, "bench", "out")
IMAGE = os.environ.get("CRUCIBLE_ENGINE_IMAGE", "crucible-engine:debian")


def ensure_suite(name: str, count: int, seed_base: int) -> str:
    path = os.path.join(SUITES, name)
    if not os.path.exists(os.path.join(path, "manifest.txt")):
        subprocess.run([SIM, "gen-suite", "--out", path, "--count", str(count), "--seed-base", str(seed_base)],
                       check=True, stdout=subprocess.DEVNULL)
    return path


def run_native(suite_dir: str, args: list[str], threads: int = os.cpu_count() or 4) -> list[dict]:
    cmd = [SIM, "run", "--suite-dir", suite_dir, "--json", "--threads", str(threads), *args]
    p = subprocess.run(cmd, check=True, capture_output=True, text=True)
    return [json.loads(line) for line in p.stdout.splitlines() if line.startswith("{")]


def run_docker(suite_dir: str, args: list[str], threads: int = 4, cpus: str | None = None) -> list[dict]:
    """Run the engine in the Linux image with cgroup v2 delegation so
    per-planner CPU quotas apply."""
    cmd = ["docker", "run", "--rm", "--privileged", "--cgroupns=private", "-v", f"{suite_dir}:/suite:ro"]
    if cpus:
        cmd += ["--cpus", cpus]
    cmd += [IMAGE, "run", "--suite-dir", "/suite", "--json", "--threads", str(threads), *args]
    p = subprocess.run(cmd, check=True, capture_output=True, text=True)
    return [json.loads(line) for line in p.stdout.splitlines() if line.startswith("{")]


@dataclass
class Agg:
    n: int
    collision_rate: float
    at_fault_rate: float
    ttc_violation_rate: float
    progress: float
    comfort_violation: float
    miss_rate: float
    stale_fraction: float
    faults: int

    @staticmethod
    def of(rows: list[dict]) -> "Agg":
        m = [r["metrics"] for r in rows]
        n = len(m)
        return Agg(
            n=n,
            collision_rate=sum(x["collisions"] > 0 for x in m) / n,
            at_fault_rate=sum(x["at_fault_collisions"] > 0 for x in m) / n,
            ttc_violation_rate=sum(x["min_ttc_s"] < 1.5 for x in m) / n,
            progress=statistics.fmean(x["progress_ratio"] for x in m),
            comfort_violation=statistics.fmean(x["comfort_violation_fraction"] for x in m),
            miss_rate=statistics.fmean(x["deadline_miss_rate"] for x in m),
            stale_fraction=statistics.fmean(x["stale_decision_fraction"] for x in m),
            faults=sum(1 for r in rows if r.get("fault")),
        )


def machine() -> str:
    try:
        cpu = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True).stdout.strip()
    except OSError:
        cpu = ""
    return f"{platform.system()} {platform.machine()} {cpu} ({os.cpu_count()} cores)".strip()


def write_json(name: str, data) -> str:
    os.makedirs(OUT, exist_ok=True)
    path = os.path.join(OUT, name)
    with open(path, "w") as f:
        json.dump(data, f, indent=1)
    return path


def log(*a) -> None:
    print(*a, file=sys.stderr, flush=True)
