"""Render bench/RESULTS.md from the JSON written by the benchmark scripts.

    python bench/make_results.py

Every number in RESULTS.md is read from bench/out/*.json; nothing is typed
in by hand. Re-run a script, then this, and the document follows.
"""

from __future__ import annotations

import glob
import json
import os

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "out")


def load(name: str):
    p = os.path.join(OUT, name)
    return json.load(open(p)) if os.path.exists(p) else None


def pct(x: float, d: int = 1) -> str:
    return f"{100 * x:.{d}f}%"


def table(header: list[str], rows: list[list]) -> str:
    out = ["| " + " | ".join(header) + " |", "|" + "|".join("---" for _ in header) + "|"]
    out += ["| " + " | ".join(str(c) for c in r) + " |" for r in rows]
    return "\n".join(out)


def sec_targets(lines: list[str]) -> None:
    perf, thr, lat, det = load("perf_targets.json"), load("throughput_synthetic-1000.json"), \
        load("suite_latency.json"), load("determinism.json")
    rows = []
    if thr:
        one = thr["rows"][0]["realtime_factor"]
        rows.append(["Sim throughput, rule-based planner", "≥ 150× real time per core",
                     f"{one:.0f}× on one core (synthetic-1000); see experiment 1", "yes" if one >= 150 else "no"])
    nup = load("throughput_nuplan-200.json")
    if nup:
        one = nup["rows"][0]["realtime_factor"]
        rows.append(["… on converted nuPlan logs", "≥ 150×", f"{one:.0f}× on one core (nuplan-200)",
                     "yes" if one >= 150 else "no"])
    if perf:
        n, l = perf["ipc_native"], perf["ipc_linux"]
        rows.append(["Engine↔planner IPC round trip", "p99 < 200 µs",
                     f"p99 {n['p99_us']:.0f} µs (macOS), {l['p99_us']:.0f} µs (Linux image)",
                     "yes" if max(n["p99_us"], l["p99_us"]) < 200 else "no"])
        dn, dl = perf["deadline_native"], perf["deadline_linux"]
        ok = max(dn["overshoot_ms_p99"], dl["overshoot_ms_p99"]) < 2 and min(
            dn["on_time_classified"], dl["on_time_classified"], dn["late_classified"], dl["late_classified"]) > 0.99
        rows.append(["Deadline enforcement", "1 ms resolution, overshoot p99 < 2 ms",
                     f"±1 ms around a 10 ms budget classified {pct(min(dn['on_time_classified'], dl['on_time_classified']))} / "
                     f"{pct(min(dn['late_classified'], dl['late_classified']))}; overshoot p99 "
                     f"{dn['overshoot_ms_p99']:.3f} ms (macOS), {dl['overshoot_ms_p99']:.3f} ms (Linux)", "yes" if ok else "no"])
    if lat:
        rows.append(["1,000 scenarios, 8 workers, 2 versions", "p95 < 6 min cold, < 90 s warm",
                     f"p95 {lat['cold_p95_s']:.1f} s cold, {lat['warm_p95_s']:.1f} s warm ({lat['trials']} trials)",
                     "yes" if lat["cold_p95_s"] < 360 and lat["warm_p95_s"] < 90 else "no"])
    if perf:
        ts = perf["trace_size"]
        worst = max(v["max_kb"] for v in ts.values())
        rows.append(["Trace size (15 s scenario, zstd)", "< 400 KB",
                     "; ".join(f"{k}: p50 {v['p50_kb']:.0f} KB, max {v['max_kb']:.0f} KB" for k, v in ts.items()),
                     "yes" if worst < 400 else "no"])
        api = perf["api"]
        worst = max(v["p95_ms"] for v in api.values())
        rows.append(["Report API query", "p95 < 150 ms",
                     "; ".join(f"{k} {v['p95_ms']:.1f} ms" for k, v in api.items()), "yes" if worst < 150 else "no"])
    if det:
        total = sum(p["runs"] for p in det["platforms"])
        mism = sum(p["mismatches"] or 0 for p in det["platforms"]) + sum(p["cross_platform_diffs"] for p in det["platforms"])
        rows.append(["Determinism", "0 mismatches over 10,000 runs, 2+ platforms",
                     f"{mism} mismatches over {total:,} runs on {len(det['platforms'])} platforms; see experiment 6",
                     "yes" if mism == 0 and total >= 10000 else "no"])
    if perf:
        m = perf["memory"]
        rows.append(["Worker memory", "< 500 MB RSS per concurrent scenario",
                     f"engine {m['engine_max_rss_mb']:.0f} MB + planner host {m['planner_host_max_rss_mb']:.0f} MB peak "
                     f"over {m['scenarios']} nuPlan scenarios",
                     "yes" if m["engine_max_rss_mb"] + m["planner_host_max_rss_mb"] < 500 else "no"])
    lines += ["## Performance targets", "", table(["target", "goal", "measured", "met"], rows), "",
              "Reproduce: `python bench/perf_targets.py`, `python bench/throughput.py`, "
              "`python bench/suite_latency.py`, `python bench/determinism.py`.", ""]


def sec1(lines: list[str]) -> None:
    lines += ["## 1. Throughput vs core count", ""]
    for name in ("throughput_synthetic-1000.json", "throughput_nuplan-200.json"):
        d = load(name)
        if not d:
            continue
        lines += [f"PDM planner on `{d['suite']}`, host: {d['host']}.", "",
                  table(["cores", "× real time", "per core", "scaling efficiency"],
                        [[r["cores"], f"{r['realtime_factor']:.0f}×", f"{r['per_core']:.0f}×", pct(r["efficiency"], 0)]
                         for r in d["rows"]]), "", f"{d['note']}.", "",
                  f"![throughput](throughput_{d['suite']}.png)", ""]
    lines += ["Reproduce: `python bench/throughput.py --suite synthetic-1000` (and `--suite nuplan-200`).", ""]


def sec2(lines: list[str]) -> None:
    lines += ["## 2. Collision rate, progress and comfort vs compute budget", ""]
    for key in ("pdm", "learned"):
        d = load(f"budget_sweep_{key}.json")
        if not d:
            continue
        lines += [f"**{key}** (`{d['planner']}`) in its own process under a {d['cores']}-core cgroup quota, "
                  f"miss policy `{d['policy']}`, host: {d['host']}.", ""]
        rows = []
        for suite, by in d["suites"].items():
            for b in d["budgets_ms"]:
                r = by[str(b)]
                rows.append([suite, f"{b} ms", pct(r["collision_rate"]), pct(r["at_fault_rate"]), f"{r['progress']:.3f}",
                             pct(r["comfort_violation"]), pct(r["miss_rate"])])
        lines += [table(["suite", "budget", "collision", "at fault", "progress", "comfort viol.", "deadline misses"], rows),
                  "", f"![budget sweep {key}](budget_sweep_{key}.png)", ""]
    lines += ["Reproduce: `python bench/budget_sweep.py` and "
              "`python bench/budget_sweep.py --planner learned --cores 0.1`.", ""]


def sec3(lines: list[str]) -> None:
    d = load("policies.json")
    if not d:
        return
    lines += ["## 3. Deadline-miss policies", "",
              f"`{d['planner']}` at {d['cores']} core on `{d['suite']}`.", ""]
    rows = []
    for pol, by in d["policies"].items():
        for b in d["budgets_ms"]:
            r = by[str(b)]
            rows.append([pol, f"{b} ms", pct(r["miss_rate"]), pct(r["collision_rate"]), pct(r["at_fault_rate"]),
                         f"{r['progress']:.3f}", pct(r["comfort_violation"])])
    lines += [table(["policy", "budget", "misses", "collision", "at fault", "progress", "comfort viol."], rows), "",
              "Reproduce: `python bench/policies.py`.", ""]


def sec45(lines: list[str]) -> None:
    d = load("detection.json")
    if not d:
        return
    lines += ["## 4. Regression detection power", "",
              f"Population: all {d['n_population']} scenarios of `{d['suite']}` run under the baseline and each variant. "
              "Detection = the report marks collision as regressed (paired bootstrap on all 10 metrics, BH q < 0.05), "
              "on 150 suites resampled at each size.", ""]
    rows = []
    for name, e in d["effects"].items():
        curve = " · ".join(f"{n}: {pct(p, 0)}" for n, p in e["power_curve"].items())
        rows.append([name, f"`{e['planner_b']}`", f"{pct(e['collision_rate_a'])} → {pct(e['collision_rate_b'])}",
                     f"{e['effect']:+.3f}", e["n_predicted"] or "–", e["n_for_80pct_power"] or "> 800", curve])
    lines += [table(["variant", "B", "collision rate", "paired effect", "predicted n (80%, α/10)",
                     "measured n for 80%", "power by suite size"], rows), "",
              "## 5. Sequential testing vs fixed-N", "",
              "SPRT on material discordance (H1: P(worse | discordant) = 0.75, α = 0.05, β = 0.2) on 500 independent "
              "scenario streams per variant, drawn with replacement from the population; for the null, A/B labels "
              "are also swapped at random (exchangeable under no regression), so its row is the test's false-alarm "
              "rate. The fixed-N baseline is the smallest measured suite size reaching 80% power in experiment 4 "
              "(– where none up to 800 did).", ""]
    rows = []
    for name, e in d["effects"].items():
        s = e["sprt"]
        fixed = e["n_for_80pct_power"]
        saving = f"{pct(1 - s['mean_n'] / fixed, 0)}" if fixed else "–"
        rows.append([name, pct(s["decisions"]["regression"], 0), pct(s["decisions"]["no_regression"], 0),
                     pct(s["decisions"]["undecided"], 0), f"{s['mean_n']:.0f}", f"{s['p90_n']:.0f}", fixed or "–", saving])
    lines += [table(["variant", "says regression", "says no regression", "undecided", "mean scenarios", "p90 scenarios",
                     "fixed-N", "saving"], rows), "", "Reproduce: `python bench/detection.py`.", ""]


def sec6(lines: list[str]) -> None:
    d = load("determinism.json")
    if not d:
        return
    lines += ["## 6. Determinism across platforms", "",
              f"`{d['suite']}` with `{d['planner']}`, every scenario run {d['repeats']}× per platform, planning "
              f"budget {d.get('budget_ms', 100)} ms so that host load cannot push a call past its deadline "
              "(deadline behaviour is measured separately in the performance targets). The x86-64 row runs under "
              "emulation on the arm64 host.", ""]
    rows = [[p["platform"], f"{p['runs']:,}", p["mismatches"], p["digest"], p["cross_platform_diffs"]]
            for p in d["platforms"]]
    lines += [table(["platform", "runs", "repeat mismatches", "suite digest", "scenarios differing from first row"], rows),
              "", "Reproduce: `python bench/determinism.py`.", ""]


def sec7(lines: list[str]) -> None:
    d = load("falsification.json")
    if not d:
        return
    lines += ["## 7. Falsification: minimum breaking perturbation", "",
              "Property `always(min_TTC > 1.5 s) and always(no collision)`. For each scenario that satisfies it "
              f"unperturbed: per-axis breaking points by bisection, and the smallest-norm joint perturbation found by "
              f"CMA-ES ({d['evals']} evaluations). Perturbation scale: "
              + ", ".join(f"{k} up to {v}" for k, v in d["scale"].items()) + ". Medians over scenarios; "
              "\"none\" = survives the full range on every axis.", ""]
    import statistics
    groups: dict[tuple[str, str], list] = {}
    for r in d["results"]:
        groups.setdefault((r["planner"], r["category"]), []).append(r)
    rows = []
    for (planner, cat), rs in sorted(groups.items()):
        ok = [r for r in rs if r["passing"]]
        def med(key, rs=ok):
            v = [r[key] for r in rs if r.get(key) is not None]
            return statistics.median(v) if v else None
        fmt = lambda v, f: "none" if v is None else f.format(v)
        broke = sum(1 for r in ok if r.get("min_norm") is not None)
        rows.append([planner, cat, f"{len(ok)}/{len(rs)}", fmt(med("latency_ms"), "{:.0f} ms"),
                     fmt(med("dropout"), "{:.2f}"), fmt(med("noise_m"), "{:.2f} m"), fmt(med("min_norm"), "{:.2f}"),
                     f"{broke}/{len(ok)}"])
    lines += [table(["planner", "category", "passing unperturbed", "latency to break", "dropout to break",
                     "noise to break", "min joint norm", "falsified"], rows), "",
              "Reproduce: `python bench/falsify.py`.", ""]


def sec_flagship(lines: list[str]) -> None:
    # One section per published comparison (bench/out/comparison_*.json), the
    # flagship — the one the demo opens on — first.
    paths = sorted(glob.glob(os.path.join(OUT, "comparison_*.json")),
                   key=lambda p: (os.path.basename(p) != "comparison_flagship.json", p))
    for i, path in enumerate(paths):
        d = json.load(open(path))
        head = "## Published comparisons (the public demo)" if i == 0 else ""
        if head:
            lines += [head, ""]
        lines += [f"### {d['title']}", "",
                  f"`{d['spec_a']}` (A) against `{d['spec_b']}` (B) on `{d['suite']}`, both run with "
                  f"`{d['run_args']}` in the Linux engine image. {d['n_pairs']} paired scenarios, paired bootstrap "
                  f"×{d['resamples']:,}, Benjamini–Hochberg q < {d['fdr']}. Verdict: **{d['verdict']}**; the SPRT "
                  f"decided `{d['sprt']['decision']}` after {d['sprt']['n_used']} scenarios.", ""]
        rows = [[m["name"], f"{m['mean_a']:.3f}", f"{m['mean_b']:.3f}", f"{m['delta']:+.3f}",
                 f"[{m['ci_low']:+.3f}, {m['ci_high']:+.3f}]", f"{m['q_value']:.4f}", m["verdict"]]
                for m in d["metrics"]]
        lines += [table(["metric", "A", "B", "Δ", "95% CI", "q", "verdict"], rows), ""]
    if paths:
        lines += ["Reproduce: `make demo-data` (runs `bench/export_demo.py --docker ...` once per comparison).", ""]


def main() -> None:
    lines = ["# Results", "",
             "Generated by `bench/make_results.py` from `bench/out/*.json`; every number below comes from running "
             "the system with the script named under its section.", ""]
    for f in (sec_targets, sec_flagship, sec1, sec2, sec3, sec45, sec6, sec7):
        f(lines)
    with open(os.path.join(HERE, "RESULTS.md"), "w") as fh:
        fh.write("\n".join(lines))
    print("wrote bench/RESULTS.md")


if __name__ == "__main__":
    main()
