// Canvas renderer for one side of the replay. Draws imperatively on every
// clock tick; React only owns the element.

import { pointAt } from "./chase";
import type { Replay } from "./data";

export const TICKS_PER_S = 100;

export class Clock {
  tick = 1;
  playing = false;
  speed = 1;
  max = 1500;
  private subs = new Set<() => void>();
  private raf = 0;
  private last = 0;

  subscribe(fn: () => void): () => void {
    this.subs.add(fn);
    return () => this.subs.delete(fn);
  }
  private emit() { this.subs.forEach((f) => f()); }
  set(t: number) {
    this.tick = Math.max(1, Math.min(this.max, t));
    this.emit();
  }
  toggle(on = !this.playing) {
    if (on && this.tick >= this.max) this.tick = 1;
    this.playing = on;
    this.emit();
    if (on) {
      this.last = performance.now();
      const step = (now: number) => {
        if (!this.playing) return;
        const dt = Math.min(0.1, (now - this.last) / 1000);
        this.last = now;
        this.tick = Math.min(this.max, this.tick + dt * TICKS_PER_S * this.speed);
        if (this.tick >= this.max) this.playing = false;
        this.emit();
        if (this.playing) this.raf = requestAnimationFrame(step);
      };
      this.raf = requestAnimationFrame(step);
    } else cancelAnimationFrame(this.raf);
  }
}

export interface Palette {
  bg: string; bgClear: string; road: string; roadEdge: string; ground: string; mark: string; rule: string; ink: string; ink3: string;
  ink4: string; go: string; warn: string; stop: string; ego: string; glass: string; agent: string; agentTop: string;
  object: string; ped: string; expert: string; plan: string;
}

// Hex colour to the same colour at zero alpha, so gradients to "clear" do
// not pass through black.
function clear(hex: string): string {
  const m = /^#([0-9a-f]{6})$/i.exec(hex.trim());
  if (!m) return "rgba(0,0,0,0)";
  const n = parseInt(m[1], 16);
  return `rgba(${n >> 16},${(n >> 8) & 255},${n & 255},0)`;
}

export function readPalette(el: Element): Palette {
  const s = getComputedStyle(el);
  const v = (n: string) => s.getPropertyValue(n).trim();
  return {
    bg: v("--scene"), bgClear: clear(v("--scene")), road: v("--road"), roadEdge: v("--road-edge"),
    ground: v("--ground"), mark: v("--mark"),
    rule: v("--rule"), ink: v("--ink"), ink3: v("--ink-3"), ink4: v("--ink-4"), go: v("--go"), warn: v("--warn"),
    stop: v("--stop"), ego: v("--ego"), glass: v("--glass"), agent: v("--agent"), agentTop: v("--agent-top"),
    object: v("--object"), ped: v("--ped"), expert: v("--expert"), plan: v("--plan"),
  };
}

export interface Pose { x: number; y: number; h: number; v: number; a: number }

const lerp = (a: number, b: number, f: number) => a + (b - a) * f;
function lerpAngle(a: number, b: number, f: number) {
  let d = b - a;
  while (d > Math.PI) d -= 2 * Math.PI;
  while (d < -Math.PI) d += 2 * Math.PI;
  return a + d * f;
}

// Mode codes in the trace: 0 track, 1 reuse_last, 2 hold, 3 fallback.
export const MODE_NAME = ["tracking", "reuse last plan", "holding command", "fallback braking"];

export class SideModel {
  lanes: Path2D[] = [];
  laneWidths: number[] = [];
  centerlines = new Path2D();
  expert = new Path2D();
  frameIndex: Map<number, number>[] = [];
  // Stop bar across each signalled lane at its stop line: centre, unit normal, half width.
  signals: { x: number; y: number; nx: number; ny: number; hw: number; s: string }[] = [];
  firstCollisionTick: number;
  agentType = new Map<number, { type: number; length: number; width: number }>();

  r: Replay;

  constructor(r: Replay) {
    this.r = r;
    for (const l of r.meta.lanes) {
      const p = new Path2D();
      l.pts.forEach(([x, y], i) => (i ? p.lineTo(x, y) : p.moveTo(x, y)));
      this.lanes.push(p);
      this.laneWidths.push(l.width);
      this.centerlines.addPath(p);
    }
    r.meta.expert.forEach(([x, y], i) => (i ? this.expert.lineTo(x, y) : this.expert.moveTo(x, y)));
    const lanes = new Map(r.meta.lanes.map((l) => [l.id, l]));
    for (const sg of r.meta.signals ?? []) {
      const l = lanes.get(sg.lane);
      if (!l || l.pts.length < 2) continue;
      const at = pointAt(l.pts, sg.stop ?? 0);
      this.signals.push({ x: at.x, y: at.y, nx: -at.uy, ny: at.ux, hw: l.width / 2, s: sg.s });
    }
    this.frameIndex = r.frames.map((f) => new Map(f.id.map((id, i) => [id, i])));
    for (const a of r.meta.agents) this.agentType.set(a.id, a);
    const fc = r.footer?.metrics?.first_collision_s ?? -1;
    this.firstCollisionTick = fc >= 0 ? Math.round(fc * TICKS_PER_S) : Infinity;
  }

  get nTicks() { return this.r.ticks.length; }

  pose(tick: number): Pose {
    const e = this.r.ego;
    const n = this.nTicks;
    const t = Math.max(1, Math.min(n, tick));
    const i0 = Math.floor(t) - 1, i1 = Math.min(n - 1, i0 + 1), f = t - Math.floor(t);
    const g = (i: number, k: number) => e[i * 6 + k];
    return { x: lerp(g(i0, 0), g(i1, 0), f), y: lerp(g(i0, 1), g(i1, 1), f), h: lerpAngle(g(i0, 2), g(i1, 2), f),
             v: lerp(g(i0, 3), g(i1, 3), f), a: g(i0, 4) };
  }

  mode(tick: number): number {
    let m = 0;
    for (const c of this.r.modes ?? []) {
      if (c.t > tick) break;
      m = c.m;
    }
    return m;
  }

  // The trajectory being executed at `tick`, and the plan call it came from.
  activePlan(tick: number) {
    let best: Replay["plans"][number] | null = null;
    for (const p of this.r.plans) {
      if (p.a >= 0 && p.a <= tick) best = p;
      if (p.i > tick) break;
    }
    return best;
  }

  lastCall(tick: number) {
    let best: Replay["plans"][number] | null = null;
    for (const p of this.r.plans) {
      if (p.i > tick) break;
      best = p;
    }
    return best;
  }

  agentsAt(tick: number, fn: (id: number, x: number, y: number, h: number, v: number) => void) {
    const fr = this.r.frames;
    if (!fr.length) return;
    const pos = tick / 10;
    let k0 = Math.floor(pos) - 1;
    k0 = Math.max(0, Math.min(fr.length - 1, k0));
    const k1 = Math.min(fr.length - 1, k0 + 1);
    const f = Math.max(0, Math.min(1, pos - (k0 + 1)));
    const a = fr[k0], b = fr[k1], bi = this.frameIndex[k1];
    for (let i = 0; i < a.id.length; i++) {
      const id = a.id[i];
      const j = bi.get(id);
      const s = a.s;
      if (j === undefined) {
        fn(id, s[4 * i], s[4 * i + 1], s[4 * i + 2], s[4 * i + 3]);
      } else {
        const t = b.s;
        fn(id, lerp(s[4 * i], t[4 * j], f), lerp(s[4 * i + 1], t[4 * j + 1], f),
           lerpAngle(s[4 * i + 2], t[4 * j + 2], f), lerp(s[4 * i + 3], t[4 * j + 3], f));
      }
    }
  }
}

function box(ctx: CanvasRenderingContext2D, cx: number, cy: number, h: number, l: number, w: number) {
  const c = Math.cos(h), s = Math.sin(h);
  const hl = l / 2, hw = w / 2;
  ctx.beginPath();
  ctx.moveTo(cx + hl * c - hw * s, cy + hl * s + hw * c);
  ctx.lineTo(cx - hl * c - hw * s, cy - hl * s + hw * c);
  ctx.lineTo(cx - hl * c + hw * s, cy - hl * s - hw * c);
  ctx.lineTo(cx + hl * c + hw * s, cy + hl * s - hw * c);
  ctx.closePath();
}

export interface DrawOpts { metersAcross: number; ghost: Pose | null; pal: Palette }

export function draw(ctx: CanvasRenderingContext2D, W: number, H: number, dpr: number, m: SideModel, tick: number,
                     o: DrawOpts) {
  const { pal } = o;
  const ego = m.pose(tick);
  const meta = m.r.meta;
  const wb = meta.ego_wheelbase;
  // Box centre sits half a wheelbase ahead of the rear axle.
  const ecx = ego.x + Math.cos(ego.h) * wb / 2, ecy = ego.y + Math.sin(ego.h) * wb / 2;
  const scale = (W / o.metersAcross);
  ctx.setTransform(1, 0, 0, 1, 0, 0);
  ctx.fillStyle = pal.bg;
  ctx.fillRect(0, 0, W, H);

  // Heading-up camera: the ego points up, placed low in the frame to show
  // more road ahead. World y is flipped so the map is not mirrored.
  const rot = -ego.h + Math.PI / 2;
  const c = Math.cos(rot) * scale, s = Math.sin(rot) * scale;
  const tx = W / 2, ty = H * 0.64;
  // screen = T * R * flipY * (world - ego)
  ctx.setTransform(c, -s, -s, -c, tx - (c * ecx - s * ecy), ty - (-s * ecx - c * ecy));
  const px = 1 / scale; // one device pixel in world units

  // Drivable ground that is not a lane, then lane corridors.
  const ground = new Path2D();
  for (const a of m.r.meta.areas ?? []) {
    a.pts.forEach(([x, y], i) => (i ? ground.lineTo(x, y) : ground.moveTo(x, y)));
    ground.closePath();
  }
  ctx.fillStyle = pal.ground;
  ctx.fill(ground, "evenodd");

  // Road: lane corridors, then a faint centreline dash.
  ctx.lineJoin = "round";
  ctx.lineCap = "butt";
  ctx.strokeStyle = pal.roadEdge;
  for (let i = 0; i < m.lanes.length; i++) {
    ctx.lineWidth = m.laneWidths[i] + 2 * px * dpr;
    ctx.stroke(m.lanes[i]);
  }
  ctx.strokeStyle = pal.road;
  for (let i = 0; i < m.lanes.length; i++) {
    ctx.lineWidth = m.laneWidths[i] - 2 * px * dpr;
    ctx.stroke(m.lanes[i]);
  }
  ctx.setLineDash([2.5, 3.5]);
  ctx.lineWidth = px * dpr;
  ctx.strokeStyle = pal.rule;
  ctx.stroke(m.centerlines);
  ctx.setLineDash([]);

  // Traffic signals: a stop bar across each signalled lane's stop line. Bars
  // for lanes sharing a stop line overlap; red is drawn last so it wins.
  const k = Math.floor(tick / 10);
  for (const want of ["1", "2", "3"]) {
    for (const sg of m.signals) {
      const st = sg.s[Math.min(sg.s.length - 1, k)];
      if (st !== want) continue;
      ctx.beginPath();
      ctx.moveTo(sg.x + sg.nx * sg.hw, sg.y + sg.ny * sg.hw);
      ctx.lineTo(sg.x - sg.nx * sg.hw, sg.y - sg.ny * sg.hw);
      ctx.lineWidth = 0.5;
      ctx.lineCap = "butt";
      ctx.strokeStyle = st === "3" ? pal.stop : st === "2" ? pal.warn : pal.go;
      ctx.globalAlpha = st === "1" ? 0.55 : 0.95;
      ctx.stroke();
      ctx.globalAlpha = 1;
    }
  }

  // Expert (human) path.
  ctx.lineWidth = 1.2;
  ctx.strokeStyle = pal.expert;
  ctx.lineCap = "round";
  ctx.stroke(m.expert);

  // Plan being executed; its colour is the control mode.
  const mode = m.mode(tick);
  const plan = m.activePlan(tick);
  if (plan?.p && plan.p.length >= 4) {
    ctx.beginPath();
    for (let i = 0; i < plan.p.length; i += 2) (i ? ctx.lineTo : ctx.moveTo).call(ctx, plan.p[i], plan.p[i + 1]);
    ctx.lineWidth = 2.2 * px * dpr;
    ctx.strokeStyle = mode === 3 ? pal.stop : mode ? pal.warn : pal.plan;
    ctx.globalAlpha = mode === 3 ? 0.35 : 0.9;
    ctx.stroke();
    ctx.globalAlpha = 1;
  }

  // Agents.
  const collided = tick >= m.firstCollisionTick;
  m.agentsAt(tick, (id, x, y, h) => {
    const t = m.agentType.get(id);
    if (!t) return;
    if (t.type === 1) {
      ctx.beginPath();
      ctx.arc(x, y, 0.45, 0, Math.PI * 2);
      ctx.fillStyle = pal.ped;
      ctx.fill();
      return;
    }
    box(ctx, x, y, h, t.length, t.width);
    ctx.fillStyle = t.type === 3 ? pal.ink4 : pal.agent;
    ctx.globalAlpha = t.type === 3 ? 0.55 : 0.85;
    ctx.fill();
    ctx.globalAlpha = 1;
    // heading tick
    ctx.beginPath();
    ctx.moveTo(x + Math.cos(h) * t.length * 0.2, y + Math.sin(h) * t.length * 0.2);
    ctx.lineTo(x + Math.cos(h) * t.length * 0.5, y + Math.sin(h) * t.length * 0.5);
    ctx.strokeStyle = pal.bg;
    ctx.lineWidth = 1.5 * px * dpr;
    ctx.stroke();
  });

  // Counterpart ego as a ghost outline: where the other planner is now.
  if (o.ghost) {
    const g = o.ghost;
    box(ctx, g.x + Math.cos(g.h) * wb / 2, g.y + Math.sin(g.h) * wb / 2, g.h, meta.ego_length, meta.ego_width);
    ctx.setLineDash([3 * px * dpr, 2.5 * px * dpr]);
    ctx.lineWidth = 1.4 * px * dpr;
    ctx.strokeStyle = pal.ink3;
    ctx.stroke();
    ctx.setLineDash([]);
  }

  // Ego.
  box(ctx, ecx, ecy, ego.h, meta.ego_length, meta.ego_width);
  ctx.fillStyle = collided ? pal.stop : pal.ego;
  ctx.fill();
  ctx.beginPath();
  ctx.moveTo(ecx + Math.cos(ego.h) * meta.ego_length * 0.18, ecy + Math.sin(ego.h) * meta.ego_length * 0.18);
  ctx.lineTo(ecx + Math.cos(ego.h) * meta.ego_length * 0.48, ecy + Math.sin(ego.h) * meta.ego_length * 0.48);
  ctx.strokeStyle = pal.bg;
  ctx.lineWidth = 2 * px * dpr;
  ctx.stroke();

  // Scale bar (10 m), screen space.
  ctx.setTransform(1, 0, 0, 1, 0, 0);
  const bar = 10 * scale;
  ctx.fillStyle = pal.ink3;
  ctx.fillRect(12 * dpr, H - 14 * dpr, bar, 1.5 * dpr);
  ctx.font = `500 ${10 * dpr}px "Montserrat Variable", sans-serif`;
  ctx.fillText("10 m", 12 * dpr + bar + 6 * dpr, H - 10 * dpr);
}

// Latency strip: one bar per planning cycle. Height is the planner's
// measured time as a fraction of its budget; colour is what the vehicle
// did as a result (on time, late with the old plan reused, fallback).
export function drawStrip(ctx: CanvasRenderingContext2D, W: number, H: number, dpr: number, m: SideModel,
                          tick: number, pal: Palette) {
  ctx.setTransform(1, 0, 0, 1, 0, 0);
  ctx.clearRect(0, 0, W, H);
  const n = m.nTicks;
  const budget = m.r.meta.budget_us * 1000;
  const plans = m.r.plans;
  const bw = Math.max(1, (W / Math.max(1, plans.length)) - 1 * dpr);
  // Mode bands behind the bars.
  const modes = m.r.modes ?? [];
  for (let i = 0; i < modes.length; i++) {
    if (!modes[i].m) continue;
    const end = i + 1 < modes.length ? modes[i + 1].t : n;
    ctx.fillStyle = modes[i].m === 3 ? pal.stop : pal.warn;
    ctx.globalAlpha = 0.13;
    ctx.fillRect((modes[i].t / n) * W, 0, ((end - modes[i].t) / n) * W, H);
  }
  ctx.globalAlpha = 1;
  ctx.fillStyle = pal.rule;
  ctx.fillRect(0, H - dpr, W, dpr);
  for (const p of plans) {
    const x = (p.i / n) * W;
    let color = pal.go, frac: number;
    if (p.o === 0) frac = Math.min(1, Math.max(0.08, p.l / budget));
    else if (p.o === 1 || p.o === 2) { color = pal.warn; frac = 1; }
    else { color = pal.stop; frac = 1; }
    if (p.o === 2) frac = 0.5; // skipped: planner still busy with the previous call
    if (m.mode(p.i + 1) === 3 && p.o !== 0) color = pal.stop;
    ctx.fillStyle = color;
    const h = Math.max(2 * dpr, frac * (H - 3 * dpr));
    ctx.fillRect(x, H - dpr - h, bw, h);
  }
  // Budget line at full height is implicit; cursor.
  ctx.fillStyle = pal.ink;
  ctx.fillRect((tick / n) * W - dpr / 2, 0, dpr, H);
}
