import { METRIC_LABEL, type MetricRow, type Report, type ScenarioRow } from "./data";

const CHIP_RULES: [string, (d: Record<string, number>) => [string, "stop" | "go"] | null][] = [
  ["collision", (d) => (d.collision > 0 ? ["new collision", "stop"] : d.collision < 0 ? ["collision avoided", "go"] : null)],
  ["ttc", (d) => (d.ttc_violation > 0 ? ["TTC < 1.5 s", "stop"] : d.ttc_violation < 0 ? ["TTC recovered", "go"] : null)],
  ["offroad", (d) => (d.drivable_violation > 0.005 ? ["off-road", "stop"] : d.drivable_violation < -0.005 ? ["on-road", "go"] : null)],
  ["progress", (d) => (d.progress_ratio < -0.05 ? [`progress ${(d.progress_ratio * 100).toFixed(0)}%`, "stop"] : d.progress_ratio > 0.05 ? [`progress +${(d.progress_ratio * 100).toFixed(0)}%`, "go"] : null)],
  ["miss", (d) => (d.deadline_miss_rate > 0.01 ? [`misses +${(d.deadline_miss_rate * 100).toFixed(0)}%`, "stop"] : null)],
];

function Row({ s, rank, current, onPick }: { s: ScenarioRow; rank: number; current: boolean; onPick: () => void }) {
  const chips = CHIP_RULES.map(([, f]) => f(s.deltas)).filter(Boolean) as [string, string][];
  return (
    <li>
      <button className="row" aria-current={current} onClick={onPick}>
        <span className="rank">{rank}</span>
        <span className="sid">{s.scenario_id.replace(/^nup(90s)?-|^syn-/, "")}</span>
        <span className={`score ${s.score > 0 ? "up" : "down"}`}>{s.score > 0 ? "+" : ""}{s.score.toFixed(1)}</span>
        <span className="cat">{s.category.replaceAll("_", " ")}</span>
        {chips.length > 0 && <span className="chips">{chips.map(([t, k]) => <span key={t} className={`chip ${k}`}>{t}</span>)}</span>}
      </button>
    </li>
  );
}

export function RankedList({ report, current, onPick }: { report: Report; current: string; onPick: (id: string) => void }) {
  const withTrace = report.scenarios.filter((s) => s.trace_a && s.trace_b);
  const regressed = withTrace.filter((s) => s.score > 0);
  const improved = withTrace.filter((s) => s.score < 0).sort((a, b) => a.score - b.score);
  const nReg = report.scenarios.filter((s) => s.score >= 1).length;
  const nImp = report.scenarios.filter((s) => s.score <= -1).length;
  return (
    <aside className="ranked" aria-label="scenarios by divergence">
      <div className="panel-title">
        <span>Worst first</span>
        <span className="aside">{nReg} worse · {nImp} better · {report.n_pairs} paired</span>
      </div>
      <ol>
        {regressed.map((s, i) => <Row key={s.scenario_id} s={s} rank={i + 1} current={s.scenario_id === current} onPick={() => onPick(s.scenario_id)} />)}
        {improved.length > 0 && <li className="group-label">improved</li>}
        {improved.map((s, i) => <Row key={s.scenario_id} s={s} rank={i + 1} current={s.scenario_id === current} onPick={() => onPick(s.scenario_id)} />)}
      </ol>
    </aside>
  );
}

function fmtVal(m: MetricRow, v: number) {
  if (m.name === "min_ttc_s") return v.toFixed(2);
  return v.toFixed(3);
}

// Confidence interval of the delta on a shared symmetric axis per row.
function CiBar({ m }: { m: MetricRow }) {
  const span = Math.max(Math.abs(m.ci_low), Math.abs(m.ci_high), Math.abs(m.delta), 1e-9) * 1.15;
  const x = (v: number) => 50 + (v / span) * 50;
  const bad = m.verdict === "regressed", good = m.verdict === "improved";
  const color = bad ? "var(--stop)" : good ? "var(--go)" : "var(--ink-4)";
  return (
    <svg viewBox="0 0 100 12" preserveAspectRatio="none" width="100%" height="12" role="img"
         aria-label={`95% CI ${m.ci_low.toFixed(4)} to ${m.ci_high.toFixed(4)}`}>
      <line x1="50" x2="50" y1="0" y2="12" stroke="var(--rule)" strokeWidth="1" vectorEffect="non-scaling-stroke" />
      <line x1={x(m.ci_low)} x2={x(m.ci_high)} y1="6" y2="6" stroke={color} strokeWidth="2" vectorEffect="non-scaling-stroke" />
      <line x1={x(m.delta)} x2={x(m.delta)} y1="2" y2="10" stroke={color} strokeWidth="2" vectorEffect="non-scaling-stroke" />
    </svg>
  );
}

export function MetricTable({ report }: { report: Report }) {
  const order = [...report.metrics].sort((a, b) => (a.verdict === "no_change" ? 1 : 0) - (b.verdict === "no_change" ? 1 : 0));
  return (
    <section className="card" aria-label="metrics">
      <div className="panel-title">
        <span>Metric deltas, B − A</span>
        <span className="aside">paired bootstrap ×{report.resamples.toLocaleString()} · BH q &lt; {report.fdr}</span>
      </div>
      <div className="table-scroll">
      <table className="metrics">
        <thead>
          <tr><th>metric</th><th>A</th><th>B</th><th>Δ</th><th>95% CI</th><th>q</th><th /></tr>
        </thead>
        <tbody>
          {order.map((m) => (
            <tr key={m.name}>
              <td className="name">{METRIC_LABEL[m.name] ?? m.name}</td>
              <td>{fmtVal(m, m.mean_a)}</td>
              <td>{fmtVal(m, m.mean_b)}</td>
              <td>{m.delta >= 0 ? "+" : ""}{fmtVal(m, m.delta)}</td>
              <td className="ci"><CiBar m={m} /></td>
              <td>{m.q_value < 0.0001 ? "<1e-4" : m.q_value.toFixed(4)}</td>
              <td className={`v-${m.verdict}`}>{m.verdict === "no_change" ? "–" : m.verdict}</td>
            </tr>
          ))}
        </tbody>
      </table>
      </div>
      <div className="foot">
        SPRT {report.sprt.decision.replace("_", " ")} after {report.sprt.n_used} of {report.n_pairs} scenarios
        ({report.sprt.n_discordant} discordant)
      </div>
    </section>
  );
}
