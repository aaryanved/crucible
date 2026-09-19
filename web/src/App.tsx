import { useEffect, useState } from "react";
import { BudgetCurve } from "./BudgetCurve";
import { API, LIVE, loadReport, loadRuns, loadSweeps, type Report, type Run, type Sweep } from "./data";
import { ReplayPanel } from "./ReplayPanel";
import { MetricTable, RankedList } from "./Report";

function useHash(): string {
  const [h, setH] = useState(location.hash);
  useEffect(() => {
    const on = () => setH(location.hash);
    addEventListener("hashchange", on);
    return () => removeEventListener("hashchange", on);
  }, []);
  return h;
}

function ReportView({ report, sweeps, scenario }: { report: Report; sweeps: Record<string, Sweep> | null; scenario: string }) {
  const withTrace = report.scenarios.filter((s) => s.trace_a && s.trace_b);
  const current = withTrace.find((s) => s.scenario_id === scenario) ?? withTrace[0];
  const labelA = report.planner_a ?? report.run_a?.planner ?? "A";
  const labelB = report.planner_b ?? report.run_b?.planner ?? "B";
  return (
    <div className="workspace">
      <RankedList report={report} current={current?.scenario_id ?? ""} onPick={(id) => (location.hash = `#/s/${id}`)} />
      <main className="main">
        {current ? <ReplayPanel scenario={current} labelA={labelA} labelB={labelB} /> : <div className="card empty">no traced scenarios</div>}
        <div className="lower">
          <MetricTable report={report} />
          {sweeps && <BudgetCurve sweeps={sweeps} preferSuite={report.suite} />}
        </div>
        {report.suite?.startsWith("nuplan") && (
          <footer className="attr">Scenarios converted from nuPlan (Motional), CC BY-NC-SA 4.0.</footer>
        )}
      </main>
    </div>
  );
}

function RunsView() {
  const [runs, setRuns] = useState<Run[] | null>(null);
  const [err, setErr] = useState("");
  useEffect(() => {
    if (!LIVE) return;
    let alive = true;
    const sources: EventSource[] = [];
    loadRuns().then((rs) => {
      if (!alive) return;
      setRuns(rs);
      // Live progress for anything still running.
      for (const r of rs.filter((r) => r.status === "running")) {
        const es = new EventSource(`${API}/api/runs/${r.id}/events`);
        es.addEventListener("progress", (e) => {
          const d = JSON.parse((e as MessageEvent).data);
          setRuns((cur) => cur?.map((x) => (x.id === d.id ? { ...x, n_done: d.done, n_cached: d.cached, status: d.status } : x)) ?? cur);
        });
        es.addEventListener("done", () => es.close());
        sources.push(es);
      }
    }).catch((e) => setErr(String(e)));
    return () => { alive = false; sources.forEach((s) => s.close()); };
  }, []);
  if (!LIVE) return <div className="empty">run history needs a live API (set VITE_API); this deployment serves a precomputed comparison</div>;
  if (err) return <div className="empty">{err}</div>;
  if (!runs) return <div className="empty">loading runs</div>;
  return (
    <div className="runs">
      <section className="card">
        <div className="panel-title"><span>Runs</span><span className="aside">live progress over SSE</span></div>
        <table>
          <thead><tr><th>run</th><th>suite</th><th>planner</th><th>status</th><th>progress</th><th>cached</th><th>label</th></tr></thead>
          <tbody>
            {runs.map((r) => (
              <tr key={r.id}>
                <td>{r.id}</td><td>{r.suite}</td><td>{r.planner}</td><td>{r.status}</td>
                <td><div className="bar"><i style={{ width: `${(100 * r.n_done) / Math.max(1, r.n_tasks)}%` }} /></div>
                  <span className="num">{r.n_done}/{r.n_tasks}</span></td>
                <td className="num">{r.n_cached}</td><td>{r.label}</td>
              </tr>
            ))}
          </tbody>
        </table>
      </section>
    </div>
  );
}

export default function App() {
  const hash = useHash();
  const [report, setReport] = useState<Report | null>(null);
  const [sweeps, setSweeps] = useState<Record<string, Sweep> | null>(null);
  const [err, setErr] = useState("");
  useEffect(() => {
    loadReport().then(setReport).catch((e) => setErr(String(e)));
    loadSweeps().then(setSweeps).catch(() => setSweeps(null));
  }, []);
  const onRuns = hash.startsWith("#/runs");
  const scenario = hash.startsWith("#/s/") ? decodeURIComponent(hash.slice(4)) : "";
  return (
    <div className="shell">
      <header className="topbar">
        <span className="wordmark">Crucible</span>
        {report && (
          <div className="vs">
            <span className="tag">A</span>
            <span className="who a" title={report.planner_a}>{report.planner_a}</span>
            <span className="sep">vs</span>
            <span className="tag">B</span>
            <span className="who" title={report.planner_b}>{report.planner_b}</span>
            <span className={`verdict ${report.verdict}`}>{report.verdict.replace("_", " ")}</span>
          </div>
        )}
        <nav>
          <a href="#/" aria-current={!onRuns ? "page" : undefined}>report</a>
          <a href="#/runs" aria-current={onRuns ? "page" : undefined}>runs</a>
        </nav>
        {report && <span className="meta">{report.suite} · {report.n_pairs} scenarios{report.generated_at ? ` · ${report.generated_at}` : ""}</span>}
      </header>
      {onRuns ? <RunsView /> : err ? <div className="empty">{err}</div> : report ? (
        <ReportView report={report} sweeps={sweeps} scenario={scenario} />
      ) : (
        <div className="workspace"><aside className="ranked" /><main className="main"><div className="card skeleton" style={{ height: 520 }} /></main></div>
      )}
    </div>
  );
}
