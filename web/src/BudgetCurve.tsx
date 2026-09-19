import { useMemo, useState } from "react";
import type { Sweep } from "./data";

type Key = "collision_rate" | "miss_rate" | "progress";
const KEYS: [Key, string][] = [["collision_rate", "collision"], ["miss_rate", "deadline miss"], ["progress", "progress"]];
const STYLE = [{ dash: "", color: "var(--ink)" }, { dash: "5 3", color: "var(--plan-a)" }];

export function BudgetCurve({ sweeps, preferSuite }: { sweeps: Record<string, Sweep>; preferSuite?: string }) {
  // The rule-based planner is the reference: first, solid line.
  const planners = Object.keys(sweeps).sort((a, b) => (a === "pdm" ? -1 : b === "pdm" ? 1 : a.localeCompare(b)));
  const suites = useMemo(() => [...new Set(planners.flatMap((p) => Object.keys(sweeps[p].suites)))].sort().reverse(), [planners, sweeps]);
  const [suite, setSuite] = useState(preferSuite && suites.includes(preferSuite) ? preferSuite : suites[0] ?? "");
  const [key, setKey] = useState<Key>("collision_rate");
  const budgets = [...new Set(planners.flatMap((p) => sweeps[p].budgets_ms))].sort((a, b) => a - b);
  const [idx, setIdx] = useState(budgets.length - 1);
  if (!planners.length || !suite) return null;
  const budget = budgets[Math.max(0, Math.min(budgets.length - 1, idx))];

  const W = 560, H = 210, L = 44, R = 12, T = 12, B = 26;
  const lx = (b: number) => L + ((Math.log(b) - Math.log(budgets[0])) / (Math.log(budgets[budgets.length - 1]) - Math.log(budgets[0]))) * (W - L - R);
  const vals = planners.flatMap((p) => budgets.map((b) => sweeps[p].suites[suite]?.[String(b)]?.[key]).filter((v) => v !== undefined) as number[]);
  const lo = key === "progress" ? Math.min(...vals) : 0;
  const hi = Math.max(...vals, lo + 1e-6);
  const pad = (hi - lo) * 0.1;
  const y0 = key === "progress" ? lo - pad : 0, y1 = hi + pad;
  const ly = (v: number) => T + (1 - (v - y0) / (y1 - y0)) * (H - T - B);
  const ticks = [0, 0.25, 0.5, 0.75, 1].map((f) => y0 + f * (y1 - y0));
  const pct = key !== "progress";

  return (
    <section className="card budget" aria-label="compute budget">
      <div className="panel-title">
        <span>Compute budget</span>
        <span className="seg" role="group" aria-label="suite">
          {suites.map((s) => <button key={s} aria-pressed={s === suite} onClick={() => setSuite(s)}>{s}</button>)}
        </span>
      </div>
      <div className="controls">
        <span className="budget-value">{budget}<small>ms</small></span>
        <input type="range" min={0} max={budgets.length - 1} step={1} value={idx}
               aria-label="compute budget per planning call" aria-valuetext={`${budget} ms`}
               onChange={(e) => setIdx(Number(e.target.value))} />
      </div>
      <div className="panel-title" style={{ paddingTop: 6, paddingBottom: 0 }}>
        <span className="seg" role="group" aria-label="metric">
          {KEYS.map(([k, l]) => <button key={k} aria-pressed={k === key} onClick={() => setKey(k)}>{l}</button>)}
        </span>
      </div>
      <svg viewBox={`0 0 ${W} ${H}`} role="img" aria-label={`${key} versus compute budget`}>
        <g className="axis">
          {ticks.map((v) => (
            <g key={v}>
              <line x1={L} x2={W - R} y1={ly(v)} y2={ly(v)} strokeDasharray="2 3" />
              <text x={L - 6} y={ly(v) + 3} textAnchor="end">{pct ? `${(v * 100).toFixed(0)}%` : v.toFixed(2)}</text>
            </g>
          ))}
          {budgets.map((b) => <text key={b} x={lx(b)} y={H - 8} textAnchor="middle">{b} ms</text>)}
        </g>
        {/* budgets below the chosen one are shaded: the planner does not get them */}
        <rect x={L} y={T} width={Math.max(0, lx(budget) - L)} height={H - T - B} fill="var(--asphalt-2)" opacity="0.7" />
        <line x1={lx(budget)} x2={lx(budget)} y1={T} y2={H - B} stroke="var(--ink-3)" strokeWidth="1" />
        {planners.map((p, i) => {
          const pts = budgets.map((b) => [b, sweeps[p].suites[suite]?.[String(b)]?.[key]] as [number, number | undefined])
            .filter(([, v]) => v !== undefined) as [number, number][];
          const st = STYLE[i % STYLE.length];
          return (
            <g key={p}>
              <polyline fill="none" stroke={st.color} strokeWidth="1.8" strokeDasharray={st.dash}
                        points={pts.map(([b, v]) => `${lx(b)},${ly(v)}`).join(" ")} />
              {pts.map(([b, v]) => (
                <circle key={b} cx={lx(b)} cy={ly(v)} r={b === budget ? 4.5 : 2.5}
                        fill={b === budget ? st.color : "var(--asphalt-1)"} stroke={st.color} strokeWidth="1.5" />
              ))}
            </g>
          );
        })}
      </svg>
      <div className="readout">
        {planners.map((p, i) => {
          const r = sweeps[p].suites[suite]?.[String(budget)];
          const s = sweeps[p];
          return (
            <div key={p}>
              <div className="who"><i style={{ background: STYLE[i % STYLE.length].color }} />{s.planner.split(":")[0]} · {s.cores} core</div>
              {r ? (
                <dl>
                  <dt>collision</dt><dd>{(r.collision_rate * 100).toFixed(1)}%</dd>
                  <dt>at fault</dt><dd>{(r.at_fault_rate * 100).toFixed(1)}%</dd>
                  <dt>misses</dt><dd>{(r.miss_rate * 100).toFixed(1)}%</dd>
                  <dt>progress</dt><dd>{r.progress.toFixed(3)}</dd>
                </dl>
              ) : <dl><dt>not measured</dt><dd /></dl>}
            </div>
          );
        })}
      </div>
    </section>
  );
}
