import { useEffect, useState } from "react";
import { BudgetCurve } from "./BudgetCurve";
import { API, LIVE, loadReport, loadReportIndex, loadRuns, loadSweeps, loadTrace, type Report, type ReportSummary,
  type Run, type Sweep } from "./data";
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

function ReportView({ report, sweeps, scenario, onPick }: {
  report: Report; sweeps: Record<string, Sweep> | null; scenario: string; onPick: (id: string) => void;
}) {
  const withTrace = report.scenarios.filter((s) => s.trace_a && s.trace_b);
  const at = Math.max(0, withTrace.findIndex((s) => s.scenario_id === scenario));
  const current = withTrace[at];
  // n and p walk the ranked list; the next one's traces are fetched while
  // this one plays, so stepping through drives does not wait on 2 MB of JSON.
  useEffect(() => {
    const step = (d: number) => {
      const next = withTrace[Math.min(withTrace.length - 1, Math.max(0, at + d))];
      if (next && next !== current) onPick(next.scenario_id);
    };
    const onKey = (e: KeyboardEvent) => {
      if ((e.target as HTMLElement).tagName === "INPUT" || e.metaKey || e.ctrlKey) return;
      if (e.key === "n") step(1);
      if (e.key === "p") step(-1);
    };
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, [at, current, onPick, withTrace]);
  useEffect(() => {
    const next = withTrace[at + 1];
    if (!next) return;
    const id = setTimeout(() => { void loadTrace(next.trace_a); void loadTrace(next.trace_b); }, 1500);
    return () => clearTimeout(id);
  }, [at, withTrace]);
  const labelA = report.planner_a ?? report.run_a?.planner ?? "A";
  const labelB = report.planner_b ?? report.run_b?.planner ?? "B";
  return (
    <div className="workspace">
      <RankedList report={report} current={current?.scenario_id ?? ""} onPick={onPick} />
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

// #/            the first comparison
// #/r/<id>      a named comparison
// #/s/<sid>     a scenario within the current comparison
function parseHash(hash: string): { report: string; scenario: string; runs: boolean } {
  const h = hash.replace(/^#\/?/, "");
  if (h.startsWith("runs")) return { report: "", scenario: "", runs: true };
  const m = /^r\/([^/]+)(?:\/s\/(.+))?$/.exec(h);
  if (m) return { report: decodeURIComponent(m[1]), scenario: m[2] ? decodeURIComponent(m[2]) : "", runs: false };
  const s = /^s\/(.+)$/.exec(h);
  return { report: "", scenario: s ? decodeURIComponent(s[1]) : "", runs: false };
}

export default function App() {
  const hash = useHash();
  const route = parseHash(hash);
  const [index, setIndex] = useState<ReportSummary[]>([]);
  const [sweeps, setSweeps] = useState<Record<string, Sweep> | null>(null);
  // Which comparison the loaded report belongs to, so switching shows the
  // loading state rather than the previous report's numbers.
  const [loaded, setLoaded] = useState<{ id: string; report: Report | null; err: string }>(
    { id: "", report: null, err: "" });
  const current = route.report || index[0]?.id || "flagship";
  const report = loaded.id === current ? loaded.report : null;
  const err = loaded.id === current ? loaded.err : "";

  useEffect(() => {
    loadReportIndex().then(setIndex).catch(() => setIndex([]));
    loadSweeps().then(setSweeps).catch(() => setSweeps(null));
  }, []);
  useEffect(() => {
    let alive = true;
    loadReport(current)
      .then((r) => alive && setLoaded({ id: current, report: r, err: "" }))
      .catch((e) => alive && setLoaded({ id: current, report: null, err: String(e) }));
    return () => { alive = false; };
  }, [current]);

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
          {index.length > 1 && (
            <span className="seg" role="group" aria-label="comparison">
              {index.map((r) => (
                <button key={r.id} aria-pressed={r.id === current} title={`${r.suite} · ${r.n_pairs} scenarios`}
                        onClick={() => (location.hash = `#/r/${encodeURIComponent(r.id)}`)}>
                  {r.suite?.replace("nuplan-", "") ?? r.id}
                </button>
              ))}
            </span>
          )}
          <a href="#/runs" aria-current={route.runs ? "page" : undefined}>runs</a>
          <a href="https://github.com/aaryanved/crucible" target="_blank" rel="noreferrer">source</a>
        </nav>
        {report && (
          <span className="meta" title={report.generated_at}>
            {report.title ? <b>{report.title}</b> : null}
            {report.suite} · {report.n_pairs} scenarios
          </span>
        )}
      </header>
      {route.runs ? <RunsView /> : err ? <div className="empty">{err}</div> : report ? (
        <ReportView report={report} sweeps={sweeps} scenario={route.scenario}
                    onPick={(id) => (location.hash = `#/r/${encodeURIComponent(current)}/s/${encodeURIComponent(id)}`)} />
      ) : (
        <div className="workspace"><aside className="ranked" /><main className="main"><div className="card skeleton" style={{ height: 520 }} /></main></div>
      )}
    </div>
  );
}
