import { useEffect, useMemo, useRef, useState, useSyncExternalStore } from "react";
import { loadTrace, METRIC_LABEL, type Replay, type ScenarioRow } from "./data";
import { drawChase, Ground } from "./chase";
import { Clock, draw, drawStrip, MODE_NAME, readPalette, SideModel, TICKS_PER_S, type Palette } from "./replay";

export type View = "chase" | "map";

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

function Pane({ side, model, ground, other, clock, view, zoom, pal, label }: {
  side: "A" | "B"; model: SideModel | null; ground: Ground | null; other: SideModel | null; clock: Clock; view: View;
  zoom: number; pal: Palette | null; label: string;
}) {
  const speed = useRef<HTMLDivElement>(null);
  const sub = useRef<HTMLDivElement>(null);
  const [banner, setBanner] = useState<{ kind: string; text: string } | null>(null);
  const render = useMemo(() => () => {
    const c = canvas.current;
    if (!c || !model || !pal) return;
    const ctx = c.getContext("2d");
    if (!ctx) return;
    const dpr = window.devicePixelRatio || 1;
    const t = clock.tick;
    const ghost = other ? other.pose(t) : null;
    if (view === "chase" && ground) drawChase(ctx, c.width, c.height, dpr, model, ground, t, { distance: zoom, ghost, pal });
    else draw(ctx, c.width, c.height, dpr, model, t, { metersAcross: zoom * 7, ghost, pal });
    const p = model.pose(t);
    const call = model.lastCall(t);
    const mode = model.mode(t);
    if (speed.current) speed.current.textContent = String(Math.round(Math.abs(p.v) * 3.6));
    if (sub.current) {
      const lat = call && call.l >= 0 ? `${(call.l / 1e6).toFixed(1)} ms` : "busy";
      sub.current.textContent = `plan ${lat} · ${p.a >= 0 ? "+" : "−"}${Math.abs(p.a).toFixed(1)} m/s²`;
    }
    const kind = t >= model.firstCollisionTick ? "collision" : mode ? MODE_NAME[mode] : "";
    setBanner((b) => (b?.text === kind ? b : kind ? { kind: kind === "collision" || mode === 3 ? "stop" : "warn", text: kind } : null));
  // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [model, ground, other, pal, zoom, view, clock]);
  const canvas = useCanvas(render);
  useEffect(() => { render(); return clock.subscribe(render); }, [clock, render]);
  return (
    <div className={`pane side-${side.toLowerCase()}`}>
      <canvas ref={canvas} aria-label={`replay ${side}`} />
      <div className="label"><span className="tag">{side}</span><span className="name">{label}</span></div>
      <div className="speedo" aria-live="off">
        <div className="kmh" ref={speed}>0</div>
        <div className="unit">km/h</div>
        <div className="sub" ref={sub} />
      </div>
      {banner && <div className={`banner ${banner.kind}`}>{banner.text}</div>}
      {!model && <div className="empty overlay">loading drive</div>}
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

function Transport({ clock, marks }: { clock: Clock; marks: { tick: number; who: string }[] }) {
  const tick = useClockValue(clock, (c) => Math.floor(c.tick));
  const playing = useClockValue(clock, (c) => c.playing);
  const speed = useClockValue(clock, (c) => c.speed);
  const max = useClockValue(clock, (c) => c.max);
  const secs = (t: number) => {
    const s = t / TICKS_PER_S;
    return `${Math.floor(s / 60)}:${(s % 60).toFixed(1).padStart(4, "0")}`;
  };
  return (
    <div className="transport">
      <button className="btn play" aria-pressed={playing} onClick={() => clock.toggle()} title="space"
              aria-label={playing ? "pause" : "play"}>
        {playing
          ? <svg viewBox="0 0 12 12" width="12" height="12"><rect x="2" y="1.5" width="3" height="9" /><rect x="7" y="1.5" width="3" height="9" /></svg>
          : <svg viewBox="0 0 12 12" width="12" height="12"><path d="M3 1.5 L10.5 6 L3 10.5 Z" /></svg>}
      </button>
      <div className="seg" role="group" aria-label="speed">
        {[1, 2, 4, 8].map((s) => (
          <button key={s} aria-pressed={speed === s} onClick={() => { clock.speed = s; clock.set(clock.tick); }}>{s}×</button>
        ))}
      </div>
      <div className="scrub">
        <input type="range" min={1} max={max} step={1} value={tick} aria-label="scrub"
               onChange={(e) => clock.set(Number(e.target.value))} />
        {marks.map((m) => (
          <button key={m.who} className="mark" style={{ left: `${(100 * m.tick) / Math.max(1, max)}%` }}
                  onClick={() => clock.set(Math.max(1, m.tick - 300))} title={`${m.who} collides at ${secs(m.tick)}`}>
            {m.who}
          </button>
        ))}
      </div>
      <span className="clock">{secs(tick)}<span className="t"> / {secs(max)}</span></span>
    </div>
  );
}

function fmt(k: string, v: number | null | undefined) {
  if (v === null || v === undefined) return "–";
  if (k === "collisions" || k === "at_fault_collisions" || k === "red_light_violations") return String(v);
  if (k === "min_ttc_s") return v >= 4 ? "≥4.0" : v.toFixed(1);
  return v.toFixed(3);
}

const SNAP_KEYS: [string, string, boolean][] = [
  ["collisions", "collisions", true], ["red_light_violations", "red lights", true], ["min_ttc_s", "min TTC s", false],
  ["progress_ratio", "progress", false],
  ["drivable_violation_fraction", "off-road", true], ["comfort_violation_fraction", "comfort viol.", true],
  ["deadline_miss_rate", "miss rate", true],
];

export function ReplayPanel({ scenario, labelA, labelB }: { scenario: ScenarioRow; labelA: string; labelB: string }) {
  const [clock] = useState(() => new Clock());
  const root = useRef<HTMLDivElement>(null);
  const pal = usePalette(root);
  // Keyed by scenario id: a stale pair is never shown against a new one.
  const [loaded, setLoaded] = useState<{ id: string; a: SideModel | null; b: SideModel | null; err: string }>(
    { id: "", a: null, b: null, err: "" });
  const fresh = loaded.id === scenario.scenario_id;
  const a = fresh ? loaded.a : null;
  const b = fresh ? loaded.b : null;
  const missing = !scenario.trace_a || !scenario.trace_b;
  const err = missing ? "no trace recorded for this scenario" : fresh ? loaded.err : "";
  const [view, setView] = useState<View>("chase");
  const [cam, setCam] = useState(1);
  const ga = useMemo(() => (a ? new Ground(a) : null), [a]);
  const gb = useMemo(() => (b ? new Ground(b) : null), [b]);
  // Camera distance behind the ego (chase), or map scale (map).
  const zoom = [9, 15, 26][cam];

  useEffect(() => {
    let live = true;
    const id = scenario.scenario_id;
    clock.toggle(false);
    if (!scenario.trace_a || !scenario.trace_b) return;
    Promise.all([loadTrace(scenario.trace_a), loadTrace(scenario.trace_b)]).then(([ra, rb]: [Replay, Replay]) => {
      if (!live) return;
      const ma = new SideModel(ra), mb = new SideModel(rb);
      clock.max = Math.min(ma.nTicks, mb.nTicks);
      // Drives play from the start; the timeline marks each side's first collision.
      clock.set(1);
      setLoaded({ id, a: ma, b: mb, err: "" });
      clock.toggle(true);
    }).catch((e) => live && setLoaded({ id, a: null, b: null, err: String(e) }));
    return () => { live = false; clock.toggle(false); };
  }, [scenario, clock]);

  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      if ((e.target as HTMLElement).tagName === "INPUT") return;
      if (e.code === "Space") { e.preventDefault(); clock.toggle(); }
      if (e.code === "ArrowRight") clock.set(clock.tick + (e.shiftKey ? 1000 : 100));
      if (e.code === "ArrowLeft") clock.set(clock.tick - (e.shiftKey ? 1000 : 100));
      if (e.key === "v") setView((v) => (v === "chase" ? "map" : "chase"));
    };
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, [clock]);

  const marks = [
    ...(a && Number.isFinite(a.firstCollisionTick) ? [{ tick: a.firstCollisionTick, who: "A" }] : []),
    ...(b && Number.isFinite(b.firstCollisionTick) ? [{ tick: b.firstCollisionTick, who: "B" }] : []),
  ];

  return (
    <section className="card replay" ref={root} aria-label="replay">
      <div className="scenario-head">
        <h1>{scenario.scenario_id}</h1>
        <span className="cat">{scenario.category.replaceAll("_", " ")}</span>
        <span className="seg" role="group" aria-label="view">
          {(["chase", "map"] as View[]).map((v) => <button key={v} aria-pressed={view === v} onClick={() => setView(v)}>{v}</button>)}
        </span>
        <span className="seg" role="group" aria-label="camera distance">
          {["near", "mid", "far"].map((z, i) => <button key={z} aria-pressed={cam === i} onClick={() => setCam(i)}>{z}</button>)}
        </span>
      </div>
      {err ? <div className="empty">{err}</div> : (
        <>
          <div className="panes">
            <Pane side="A" model={a} ground={ga} other={b} clock={clock} view={view} zoom={zoom} pal={pal} label={labelA} />
            <Pane side="B" model={b} ground={gb} other={a} clock={clock} view={view} zoom={zoom} pal={pal} label={labelB} />
          </div>
          <Transport clock={clock} marks={marks} />
          <div className="strips">
            <Strip model={a} clock={clock} pal={pal} who="A" />
            <Strip model={b} clock={clock} pal={pal} who="B" />
          </div>
          <div className="legend">
            <span><i style={{ background: "var(--go)" }} />on time</span>
            <span><i style={{ background: "var(--warn)" }} />late · reusing plan</span>
            <span><i style={{ background: "var(--stop)" }} />fallback · fault</span>
            <span>bar height = compute ÷ budget</span>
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
