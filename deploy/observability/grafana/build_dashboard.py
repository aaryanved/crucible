"""Generates dashboards/crucible.json. Edit the panel list here, not the JSON.

    python deploy/observability/grafana/build_dashboard.py
"""

import json
import os

PANELS = [
    # (title, unit, [(expr, legend)], width)
    ("Queue depth", "short", [("max(crucible_queue_depth)", "waiting"), ("max(crucible_queue_in_flight)", "leased")], 8),
    ("Task throughput", "ops", [('sum by (outcome) (rate(crucible_tasks_total[5m]))', "{{outcome}}")], 8),
    ("Task duration", "s", [
        ("histogram_quantile(0.5, sum by (le) (rate(crucible_task_duration_seconds_bucket[5m])))", "p50"),
        ("histogram_quantile(0.95, sum by (le) (rate(crucible_task_duration_seconds_bucket[5m])))", "p95")], 8),
    ("Deadline miss rate (per scenario)", "percentunit", [
        ("histogram_quantile(0.5, sum by (le) (rate(crucible_deadline_miss_rate_bucket[15m])))", "p50"),
        ("histogram_quantile(0.95, sum by (le) (rate(crucible_deadline_miss_rate_bucket[15m])))", "p95")], 8),
    ("IPC overhead", "s", [
        ("histogram_quantile(0.5, sum by (le) (rate(crucible_ipc_round_trip_seconds_bucket[5m])))", "p50"),
        ("histogram_quantile(0.99, sum by (le) (rate(crucible_ipc_round_trip_seconds_bucket[5m])))", "p99")], 8),
    ("Cache hit ratio", "percentunit", [
        ("sum(rate(crucible_cache_hits_total[30m])) / sum(rate(crucible_cache_lookups_total[30m]))", "hit ratio")], 8),
    ("Planner faults", "ops", [('sum by (kind) (rate(crucible_planner_faults_total[5m]))', "{{kind}}")], 8),
    ("Determinism mismatches", "short", [("sum(increase(crucible_determinism_mismatch_total[1h]))", "last hour")], 8),
    ("Buffered writes", "short", [
        ("sum(increase(crucible_traces_spooled_total[1h]))", "traces spooled"),
        ("sum(increase(crucible_results_spooled_total[1h]))", "results spooled"),
        ("sum(increase(crucible_pack_hash_mismatch_total[1h]))", "pack hash mismatches")], 8),
]


def build():
    panels, x, y = [], 0, 0
    for i, (title, unit, targets, w) in enumerate(PANELS):
        if x + w > 24:
            x, y = 0, y + 8
        panels.append({
            "id": i + 1, "type": "timeseries", "title": title,
            "gridPos": {"x": x, "y": y, "w": w, "h": 8},
            "datasource": {"type": "prometheus", "uid": "prometheus"},
            "fieldConfig": {"defaults": {"unit": unit, "custom": {"lineWidth": 1, "fillOpacity": 0}}, "overrides": []},
            "options": {"legend": {"displayMode": "list", "placement": "bottom"}},
            "targets": [{"expr": e, "legendFormat": l, "refId": chr(65 + j)} for j, (e, l) in enumerate(targets)],
        })
        x += w
    return {"uid": "crucible", "title": "Crucible", "schemaVersion": 39, "version": 1, "refresh": "30s",
            "time": {"from": "now-6h", "to": "now"}, "tags": ["crucible"], "panels": panels}


if __name__ == "__main__":
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "dashboards", "crucible.json")
    with open(out, "w") as f:
        json.dump(build(), f, indent=2)
    print("wrote", out)
