import { useEffect, useMemo, useRef, useState, useSyncExternalStore } from "react";
import { loadTrace, METRIC_LABEL, type Replay, type ScenarioRow } from "./data";
import { Clock, draw, drawStrip, MODE_NAME, readPalette, SideModel, TICKS_PER_S, type Palette } from "./replay";

function useClockValue<T>(clock: Clock, sel: (c: Clock) => T): T {
  return useSyncExternalStore((cb) => clock.subscribe(cb), () => sel(clock));
}

function usePalette(el: React.RefObject<HTMLElement | null>): Palette | null {
  const [pal, setPal] = useState<Palette | null>(null);
  useEffect(() => {
    if (!el.current) return;
    const update = () => el.current && setPal(readPalette(el.current));
    update();
    const mq = matchMedia("(prefers-color-scheme: dark)");
    mq.addEventListener("change", update);
    return () => mq.removeEventListener("change", update);
  }, [el]);
  return pal;
}

// Keeps a canvas's backing store matched to its CSS size and devicePixelRatio.
function useCanvas(onResize: () => void) {
  const ref = useRef<HTMLCanvasElement>(null);
  useEffect(() => {
    const c = ref.current;
    if (!c) return;
    const ro = new ResizeObserver(() => {
      const dpr = window.devicePixelRatio || 1;
      c.width = Math.round(c.clientWidth * dpr);
      c.height = Math.round(c.clientHeight * dpr);
      onResize();
    });
    ro.observe(c);
    return () => ro.disconnect();
  }, [onResize]);
  return ref;
}

function Pane({ side, model, other, clock, zoom, pal, label }: {
  side: "A" | "B"; model: SideModel | null; other: SideModel | null; clock: Clock; zoom: number; pal: Palette | null; label: string;
}) {
  const hud = useRef<HTMLDivElement>(null);
  const [banner, setBanner] = useState<{ kind: string; text: string } | null>(null);
  const render = useMemo(() => () => {
    const c = canvas.current;
    if (!c || !model || !pal) return;
    const ctx = c.getContext("2d");
    if (!ctx) return;
    const dpr = window.devicePixelRatio || 1;
    const t = clock.tick;
    draw(ctx, c.width, c.height, dpr, model, t, { metersAcross: zoom, ghost: other ? other.pose(t) : null, pal });
    const p = model.pose(t);
    const call = model.lastCall(t);
    const mode = model.mode(t);
    if (hud.current) {
      const lat = call && call.l >= 0 ? `${(call.l / 1e6).toFixed(2)} ms` : "busy";
      hud.current.innerHTML = `<b>${(p.v * 3.6).toFixed(1)}</b> km/h &nbsp; a ${p.a >= 0 ? "+" : ""}${p.a.toFixed(2)}<br>plan ${lat}`;
    }
    const kind = t >= model.firstCollisionTick ? "collision" : mode ? MODE_NAME[mode] : "";
    setBanner((b) => (b?.text === kind ? b : kind ? { kind: kind === "collision" || mode === 3 ? "stop" : "warn", text: kind } : null));
  // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [model, other, pal, zoom, clock]);
  const canvas = useCanvas(render);
  useEffect(() => { render(); return clock.subscribe(render); }, [clock, render]);
  return (
    <div className="pane">
      <canvas ref={canvas} aria-label={`replay ${side}`} />
      <div className="label"><span className="tag">{side}</span><span>{label}</span></div>
      <div className="hud" ref={hud} />
      {banner && <div className={`banner ${banner.kind}`}>{banner.text}</div>}
      {!model && <div className="empty" style={{ position: "absolute", inset: 0 }}>loading trace</div>}
    </div>
  );
}

function Strip({ model, clock, pal, who }: { model: SideModel | null; clock: Clock; pal: Palette | null; who: string }) {
  const render = useMemo(() => () => {
    const c = canvas.current;
    if (!c || !model || !pal) return;
    const ctx = c.getContext("2d");
    if (ctx) drawStrip(ctx, c.width, c.height, window.devicePixelRatio || 1, model, clock.tick, pal);
  // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [model, pal, clock]);
  const canvas = useCanvas(render);
  useEffect(() => { render(); return clock.subscribe(render); }, [clock, render]);
  const seek = (e: React.PointerEvent<HTMLCanvasElement>) => {
    if (e.buttons !== 1 && e.type !== "pointerdown") return;
    const r = e.currentTarget.getBoundingClientRect();
    clock.set(((e.clientX - r.left) / r.width) * clock.max);
  };
  return (
    <div className="strip">
      <span className="who">{who}</span>
      <canvas ref={canvas} onPointerDown={seek} onPointerMove={seek} aria-label={`planner latency ${who}`} />
    </div>
  );
}

function Transport({ clock }: { clock: Clock }) {
  const tick = useClockValue(clock, (c) => Math.floor(c.tick));
  const playing = useClockValue(clock, (c) => c.playing);
  const speed = useClockValue(clock, (c) => c.speed);
  return (
    <div className="transport">
      <button className="btn" aria-pressed={playing} onClick={() => clock.toggle()} title="space">
        {playing ? "pause" : "play"}
      </button>
      <div className="seg" role="group" aria-label="speed">
        {[0.25, 1, 4].map((s) => (
          <button key={s} aria-pressed={speed === s} onClick={() => { clock.speed = s; clock.set(clock.tick); }}>{s}×</button>
        ))}
      </div>
      <input type="range" min={1} max={clock.max} step={1} value={tick} aria-label="scrub"
             onChange={(e) => clock.set(Number(e.target.value))} />
      <span className="clock"><span className="t">T+</span>{String(tick).padStart(4, "0")} · {(tick / TICKS_PER_S).toFixed(2)} s</span>
    </div>
  );
}

function fmt(k: string, v: number | null | undefined) {
  if (v === null || v === undefined) return "–";
  if (k === "collisions" || k === "at_fault_collisions") return String(v);
  if (k === "min_ttc_s") return v >= 4 ? "≥4.0" : v.toFixed(1);
  return v.toFixed(3);
}

const SNAP_KEYS: [string, string, boolean][] = [
  ["collisions", "collisions", true], ["min_ttc_s", "min TTC s", false], ["progress_ratio", "progress", false],
  ["drivable_violation_fraction", "off-road", true], ["comfort_violation_fraction", "comfort viol.", true],
  ["deadline_miss_rate", "miss rate", true],
];

export function ReplayPanel({ scenario, labelA, labelB }: { scenario: ScenarioRow; labelA: string; labelB: string }) {
  const clockRef = useRef<Clock>(new Clock());
  const clock = clockRef.current;
  const root = useRef<HTMLDivElement>(null);
  const pal = usePalette(root);
  const [a, setA] = useState<SideModel | null>(null);
  const [b, setB] = useState<SideModel | null>(null);
  const [err, setErr] = useState("");
  const [zoom, setZoom] = useState(70);

  useEffect(() => {
    let live = true;
    setA(null); setB(null); setErr("");
    clock.toggle(false);
    if (!scenario.trace_a || !scenario.trace_b) { setErr("no trace recorded for this scenario"); return; }
    Promise.all([loadTrace(scenario.trace_a), loadTrace(scenario.trace_b)]).then(([ra, rb]: [Replay, Replay]) => {
      if (!live) return;
      const ma = new SideModel(ra), mb = new SideModel(rb);
      clock.max = Math.min(ma.nTicks, mb.nTicks);
      // Open just before the first divergence that matters: the earlier collision, if any.
      const fc = Math.min(ma.firstCollisionTick, mb.firstCollisionTick);
      clock.set(Number.isFinite(fc) ? Math.max(1, fc - 250) : 1);
      setA(ma); setB(mb);
      clock.toggle(true);
    }).catch((e) => live && setErr(String(e)));
    return () => { live = false; clock.toggle(false); };
  }, [scenario, clock]);

  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      if ((e.target as HTMLElement).tagName === "INPUT") return;
      if (e.code === "Space") { e.preventDefault(); clock.toggle(); }
      if (e.code === "ArrowRight") clock.set(clock.tick + (e.shiftKey ? 100 : 10));
      if (e.code === "ArrowLeft") clock.set(clock.tick - (e.shiftKey ? 100 : 10));
    };
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, [clock]);

  return (
    <section className="card" ref={root} aria-label="replay">
      <div className="scenario-head">
        <h1>{scenario.scenario_id}</h1>
        <span className="cat">{scenario.category.replaceAll("_", " ")}</span>
        <span style={{ marginLeft: "auto" }} className="seg" role="group" aria-label="zoom">
          {[40, 70, 120].map((z) => <button key={z} aria-pressed={zoom === z} onClick={() => setZoom(z)}>{z} m</button>)}
        </span>
      </div>
      {err ? <div className="empty">{err}</div> : (
        <>
          <div className="panes">
            <Pane side="A" model={a} other={b} clock={clock} zoom={zoom} pal={pal} label={labelA} />
            <Pane side="B" model={b} other={a} clock={clock} zoom={zoom} pal={pal} label={labelB} />
          </div>
          <Transport clock={clock} />
          <div className="strips">
            <Strip model={a} clock={clock} pal={pal} who="A" />
            <Strip model={b} clock={clock} pal={pal} who="B" />
          </div>
          <div className="legend">
            <span><i style={{ background: "var(--go)" }} />on time</span>
            <span><i style={{ background: "var(--warn)" }} />late · reusing plan</span>
            <span><i style={{ background: "var(--stop)" }} />fallback / fault</span>
            <span>bar height = compute / budget</span>
          </div>
        </>
      )}
      <div className="deltas">
        {SNAP_KEYS.map(([k, label, worseHigh]) => {
          const va = scenario.a[k], vb = scenario.b[k];
          const d = (vb ?? 0) - (va ?? 0);
          const cls = Math.abs(d) < 1e-9 ? "" : (d > 0) === worseHigh ? "stop" : "go";
          return (
            <div className="delta" key={k}>
              <div className="k">{label}</div>
              <div className={`v ${cls}`}>{fmt(k, va)}<span className="arrow">→</span><b>{fmt(k, vb)}</b></div>
            </div>
          );
        })}
      </div>
    </section>
  );
}

export { METRIC_LABEL };
