// Chase-camera view of one side of the replay: a perspective camera behind
// and above the ego, road surfaces and markings on the ground plane, and
// every vehicle as a lit, extruded box. Plain canvas 2D: points are
// transformed into the camera frame, clipped at the near plane, projected.

import type { Palette, SideModel } from "./replay";

export interface ChaseOpts { distance: number; ghost: import("./replay").Pose | null; pal: Palette }

const NEAR = 0.8;       // m, near clipping plane
const FAR = 170;        // m, nothing beyond this is drawn
const FOV_V = (52 * Math.PI) / 180;

interface Cam {
  ex: number; ey: number; ch: number; sh: number;  // ego frame origin and heading
  back: number; height: number; cp: number; sp: number;  // camera offset and pitch
  f: number; cx: number; cy: number;
}

// World point to camera space: [depth, right, up].
function toCam(c: Cam, x: number, y: number, z: number, out: number[]) {
  const dx = x - c.ex, dy = y - c.ey;
  const fwd = dx * c.ch + dy * c.sh + c.back;
  const left = -dx * c.sh + dy * c.ch;
  const up = z - c.height;
  out[0] = fwd * c.cp - up * c.sp;
  out[1] = -left;
  out[2] = fwd * c.sp + up * c.cp;
}

function project(c: Cam, p: number[]): [number, number] {
  return [c.cx + (p[1] / p[0]) * c.f, c.cy - (p[2] / p[0]) * c.f];
}

// Clip a camera-space polygon against depth >= NEAR and add it to the path.
function addPoly(c: Cam, path: Path2D, pts: number[][]) {
  const out: number[][] = [];
  for (let i = 0; i < pts.length; i++) {
    const a = pts[i], b = pts[(i + 1) % pts.length];
    const ina = a[0] >= NEAR, inb = b[0] >= NEAR;
    if (ina) out.push(a);
    if (ina !== inb) {
      const t = (NEAR - a[0]) / (b[0] - a[0]);
      out.push([NEAR, a[1] + t * (b[1] - a[1]), a[2] + t * (b[2] - a[2])]);
    }
  }
  if (out.length < 3) return;
  out.forEach((p, i) => {
    const [sx, sy] = project(c, p);
    if (i) path.lineTo(sx, sy); else path.moveTo(sx, sy);
  });
  path.closePath();
}

function addLine(c: Cam, path: Path2D, a: number[], b: number[]) {
  if (a[0] < NEAR && b[0] < NEAR) return;
  let p = a, q = b;
  if (p[0] < NEAR) { const t = (NEAR - p[0]) / (q[0] - p[0]); p = [NEAR, p[1] + t * (q[1] - p[1]), p[2] + t * (q[2] - p[2])]; }
  if (q[0] < NEAR) { const t = (NEAR - q[0]) / (p[0] - q[0]); q = [NEAR, q[1] + t * (p[1] - q[1]), q[2] + t * (p[2] - q[2])]; }
  const [x0, y0] = project(c, p), [x1, y1] = project(c, q);
  path.moveTo(x0, y0);
  path.lineTo(x1, y1);
}

// Ground-plane lane geometry, built once per trace: each lane's left and
// right edge as flat arrays, plus the stop line of every signalled lane.
export class Ground {
  edges: { l: Float64Array; r: Float64Array; cx: Float64Array; n: number; rad: number; mx: number; my: number }[] = [];
  stops: { ax: number; ay: number; bx: number; by: number; ux: number; uy: number; s: string }[] = [];
  // Drivable polygons, with a centre and radius for culling.
  areas: { pts: [number, number][]; kind: number; mx: number; my: number; rad: number }[] = [];

  constructor(m: SideModel) {
    for (const a of m.r.meta.areas ?? []) {
      if (a.pts.length < 3) continue;
      let mx = 0, my = 0;
      for (const [x, y] of a.pts) { mx += x / a.pts.length; my += y / a.pts.length; }
      let rad = 0;
      for (const [x, y] of a.pts) rad = Math.max(rad, Math.hypot(x - mx, y - my));
      this.areas.push({ pts: a.pts, kind: a.kind, mx, my, rad });
    }
    for (const lane of m.r.meta.lanes) {
      const n = lane.pts.length;
      if (n < 2) continue;
      const l = new Float64Array(2 * n), r = new Float64Array(2 * n), cx = new Float64Array(2 * n);
      const hw = lane.width / 2;
      let mx = 0, my = 0;
      for (let i = 0; i < n; i++) {
        const [x, y] = lane.pts[i];
        const [x0, y0] = lane.pts[Math.max(0, i - 1)], [x1, y1] = lane.pts[Math.min(n - 1, i + 1)];
        const len = Math.hypot(x1 - x0, y1 - y0) || 1;
        const nx = -(y1 - y0) / len, ny = (x1 - x0) / len;
        l[2 * i] = x + nx * hw; l[2 * i + 1] = y + ny * hw;
        r[2 * i] = x - nx * hw; r[2 * i + 1] = y - ny * hw;
        cx[2 * i] = x; cx[2 * i + 1] = y;
        mx += x / n; my += y / n;
      }
      let rad = 0;
      for (let i = 0; i < n; i++) rad = Math.max(rad, Math.hypot(lane.pts[i][0] - mx, lane.pts[i][1] - my));
      this.edges.push({ l, r, cx, n, rad: rad + hw, mx, my });
    }
    const byId = new Map(m.r.meta.lanes.map((l) => [l.id, l]));
    for (const sg of m.r.meta.signals ?? []) {
      const lane = byId.get(sg.lane);
      if (!lane || lane.pts.length < 2) continue;
      const at = pointAt(lane.pts, sg.stop ?? 0);
      const hw = lane.width / 2;
      this.stops.push({ ax: at.x - at.uy * hw, ay: at.y + at.ux * hw, bx: at.x + at.uy * hw, by: at.y - at.ux * hw,
                        ux: at.ux, uy: at.uy, s: sg.s });
    }
  }
}

// Point and unit tangent at arc length s along a polyline (clamped).
export function pointAt(pts: [number, number][], s: number) {
  let acc = 0;
  for (let i = 0; i + 1 < pts.length; i++) {
    const [x0, y0] = pts[i], [x1, y1] = pts[i + 1];
    const d = Math.hypot(x1 - x0, y1 - y0);
    if (d < 1e-9) continue;
    if (acc + d >= s || i + 2 === pts.length) {
      const f = Math.max(0, Math.min(1, (s - acc) / d));
      return { x: x0 + f * (x1 - x0), y: y0 + f * (y1 - y0), ux: (x1 - x0) / d, uy: (y1 - y0) / d };
    }
    acc += d;
  }
  const [x, y] = pts[0];
  return { x, y, ux: 1, uy: 0 };
}

interface Solid { d: number; draw: () => void }

// An extruded box: sides facing the camera, then the lid, lit from above.
function prism(ctx: CanvasRenderingContext2D, c: Cam, cx: number, cy: number, h: number, l: number, w: number,
               z0: number, z1: number, color: string, shade: number, edge: string | null, lid = color) {
  const ch = Math.cos(h), sh = Math.sin(h);
  const hl = l / 2, hw = w / 2;
  const base: [number, number][] = [
    [cx + hl * ch - hw * sh, cy + hl * sh + hw * ch], [cx - hl * ch - hw * sh, cy - hl * sh + hw * ch],
    [cx - hl * ch + hw * sh, cy - hl * sh - hw * ch], [cx + hl * ch + hw * sh, cy + hl * sh - hw * ch],
  ];
  const lo = base.map(([x, y]) => { const o = [0, 0, 0]; toCam(c, x, y, z0, o); return o; });
  const hi = base.map(([x, y]) => { const o = [0, 0, 0]; toCam(c, x, y, z1, o); return o; });
  if (lo.some((p) => p[0] < NEAR) || hi.some((p) => p[0] < NEAR)) return;
  // Camera position in world, for back-face tests.
  const camX = c.ex - c.ch * c.back, camY = c.ey - c.sh * c.back;
  for (let i = 0; i < 4; i++) {
    const j = (i + 1) % 4;
    const [ax, ay] = base[i], [bx, by] = base[j];
    const nx = by - ay, ny = -(bx - ax);  // outward for this winding
    const mx = (ax + bx) / 2 - camX, my = (ay + by) / 2 - camY;
    if (nx * mx + ny * my >= 0) continue;
    const p = new Path2D();
    addPoly(c, p, [lo[i], lo[j], hi[j], hi[i]]);
    ctx.fillStyle = color;
    ctx.fill(p);
    // Faces turned away from the light (from the front-left) darken.
    const len = Math.hypot(nx, ny) || 1;
    const lit = 0.5 + 0.5 * ((nx / len) * 0.6 + (ny / len) * 0.8);
    ctx.fillStyle = `rgba(0,0,0,${(shade * (1 - lit) + shade * 0.35).toFixed(3)})`;
    ctx.fill(p);
  }
  const top = new Path2D();
  addPoly(c, top, hi);
  ctx.fillStyle = lid;
  ctx.fill(top);
  if (edge) {
    ctx.strokeStyle = edge;
    ctx.lineWidth = 1;
    ctx.stroke(top);
  }
}

export function drawChase(ctx: CanvasRenderingContext2D, W: number, H: number, dpr: number, m: SideModel,
                          g: Ground, tick: number, o: ChaseOpts) {
  const { pal } = o;
  const ego = m.pose(tick);
  const meta = m.r.meta;
  const wb = meta.ego_wheelbase;
  const ecx = ego.x + Math.cos(ego.h) * wb / 2, ecy = ego.y + Math.sin(ego.h) * wb / 2;
  // Camera behind and above, aimed at the road some way ahead of the car.
  const height = o.distance * 0.52 + 1.8;
  const pitch = Math.atan2(height, o.distance + 16);
  const c: Cam = {
    ex: ecx, ey: ecy, ch: Math.cos(ego.h), sh: Math.sin(ego.h),
    back: o.distance, height, cp: Math.cos(pitch), sp: Math.sin(pitch),
    f: (H / 2) / Math.tan(FOV_V / 2), cx: W / 2, cy: H * 0.46,
  };
  ctx.setTransform(1, 0, 0, 1, 0, 0);
  ctx.fillStyle = pal.bg;
  ctx.fillRect(0, 0, W, H);

  const tmp = [0, 0, 0];
  const visible = (x: number, y: number, r: number) => {
    const dx = x - ecx, dy = y - ecy;
    if (dx * dx + dy * dy > (FAR + r) * (FAR + r)) return false;
    return dx * c.ch + dy * c.sh + c.back + r > NEAR;
  };

  // Drivable ground that is not a lane (car parks, pickup zones, junction
  // interiors): the surface the car is allowed to be on, under the lanes.
  const ground = new Path2D();
  for (const a of g.areas) {
    if (!visible(a.mx, a.my, a.rad)) continue;
    const q = a.pts.map(([x, y]) => { toCam(c, x, y, -0.02, tmp); return tmp.slice(); });
    addPoly(c, ground, q);
  }
  ctx.fillStyle = pal.ground;
  ctx.fill(ground, "evenodd");

  // Road surface and lane markings.
  const road = new Path2D(), marks = new Path2D();
  const A = [0, 0, 0], B = [0, 0, 0], C = [0, 0, 0], D = [0, 0, 0];
  for (const e of g.edges) {
    if (!visible(e.mx, e.my, e.rad)) continue;
    for (let i = 0; i + 1 < e.n; i++) {
      const x = e.cx[2 * i], y = e.cx[2 * i + 1];
      const dx = x - ecx, dy = y - ecy;
      if (dx * dx + dy * dy > FAR * FAR) continue;
      toCam(c, e.l[2 * i], e.l[2 * i + 1], 0, A);
      toCam(c, e.l[2 * i + 2], e.l[2 * i + 3], 0, B);
      toCam(c, e.r[2 * i + 2], e.r[2 * i + 3], 0, C);
      toCam(c, e.r[2 * i], e.r[2 * i + 1], 0, D);
      addPoly(c, road, [A.slice(), B.slice(), C.slice(), D.slice()]);
      addLine(c, marks, A, B);
      addLine(c, marks, D, C);
    }
  }
  ctx.fillStyle = pal.road;
  ctx.fill(road);
  ctx.strokeStyle = pal.mark;
  ctx.lineWidth = 1.1 * dpr;
  ctx.stroke(marks);

  // Stop lines, coloured by their signal.
  const k = Math.floor(tick / 10);
  for (const s of g.stops) {
    if (!visible((s.ax + s.bx) / 2, (s.ay + s.by) / 2, 4)) continue;
    const st = s.s[Math.min(s.s.length - 1, k)];
    if (st === "0") continue;
    const p = new Path2D();
    const d = 0.55;
    const q = [[s.ax, s.ay], [s.ax + s.ux * d, s.ay + s.uy * d], [s.bx + s.ux * d, s.by + s.uy * d], [s.bx, s.by]]
      .map(([x, y]) => { toCam(c, x, y, 0.01, tmp); return tmp.slice(); });
    addPoly(c, p, q);
    ctx.fillStyle = st === "3" ? pal.stop : st === "2" ? pal.warn : pal.mark;
    ctx.globalAlpha = st === "1" ? 0.5 : 0.95;
    ctx.fill(p);
    ctx.globalAlpha = 1;
  }

  // Expert (human) path: a faint dotted line on the ground.
  const exp = new Path2D();
  const ex = meta.expert;
  for (let i = 0; i + 1 < ex.length; i += 2) {
    const [x0, y0] = ex[i], [x1, y1] = ex[i + 1];
    const dx = x0 - ecx, dy = y0 - ecy;
    if (dx * dx + dy * dy > 90 * 90) continue;
    toCam(c, x0, y0, 0.02, A);
    toCam(c, x1, y1, 0.02, B);
    addLine(c, exp, A, B);
  }
  ctx.strokeStyle = pal.expert;
  ctx.lineWidth = 2 * dpr;
  ctx.stroke(exp);

  // The plan being executed, as a ribbon on the ground fading ahead.
  const mode = m.mode(tick);
  const plan = m.activePlan(tick);
  if (plan?.p && plan.p.length >= 4) {
    const pts = plan.p;
    const n = pts.length / 2;
    const hw = 0.95;
    // The ribbon starts clear of the car: the first few metres sit under the
    // bonnet, where they would read as paint on the roof.
    const skip = (meta.ego_wheelbase + meta.ego_length) * 0.5 + 1.5;
    ctx.fillStyle = mode === 3 ? pal.stop : mode ? pal.warn : pal.plan;
    // A stale or fallback plan is drawn fainter: it is what the car is
    // still tracking, not what it would choose now.
    const peak = mode === 3 ? 0.3 : mode ? 0.34 : 0.62;
    for (let i = 0; i + 1 < n; i++) {
      const x0 = pts[2 * i], y0 = pts[2 * i + 1], x1 = pts[2 * i + 2], y1 = pts[2 * i + 3];
      const len = Math.hypot(x1 - x0, y1 - y0);
      if (len < 1e-3 || Math.hypot(x0 - ego.x, y0 - ego.y) < skip) continue;
      const nx = -(y1 - y0) / len * hw, ny = (x1 - x0) / len * hw;
      const p = new Path2D();
      const q = [[x0 + nx, y0 + ny], [x1 + nx, y1 + ny], [x1 - nx, y1 - ny], [x0 - nx, y0 - ny]]
        .map(([x, y]) => { toCam(c, x, y, 0.03, tmp); return tmp.slice(); });
      addPoly(c, p, q);
      // Fades in over its first few metres so it does not butt against the
      // car, and out with distance.
      const rise = Math.min(1, (Math.hypot(x0 - ego.x, y0 - ego.y) - skip) / 6);
      ctx.globalAlpha = (peak * (1 - i / n) + 0.06) * rise;
      ctx.fill(p);
    }
    ctx.globalAlpha = 1;
  }

  // Everything with height, far to near.
  const solids: Solid[] = [];
  const dist = (x: number, y: number) => {
    toCam(c, x, y, 0, tmp);
    return tmp[0];
  };
  m.agentsAt(tick, (id, x, y, h) => {
    const t = m.agentType.get(id);
    if (!t || !visible(x, y, 6)) return;
    const d = dist(x, y);
    if (d < NEAR + 1) return;
    if (t.type === 1) {
      solids.push({ d, draw: () => prism(ctx, c, x, y, h, 0.5, 0.5, 0, 1.75, pal.ped, 0.5, null) });
    } else if (t.type === 3) {
      solids.push({ d, draw: () => prism(ctx, c, x, y, h, Math.min(2, Math.max(0.3, t.length)), Math.min(2, Math.max(0.3, t.width)), 0, 0.7, pal.object, 0.35, null) });
    } else {
      const tall = t.type === 2 ? 1.6 : t.length > 7 ? 3.1 : 1.55;
      solids.push({ d, draw: () => {
        prism(ctx, c, x, y, h, t.length, t.width, 0.18, tall * 0.62, pal.agent, 0.55, null);
        prism(ctx, c, x - Math.cos(h) * t.length * 0.06, y - Math.sin(h) * t.length * 0.06, h,
              t.length * (t.length > 7 ? 1 : 0.56), t.width * 0.9, tall * 0.62, tall, pal.agentTop, 0.5, null);
      } });
    }
  });
  if (o.ghost) {
    const gp = o.ghost;
    const gx = gp.x + Math.cos(gp.h) * wb / 2, gy = gp.y + Math.sin(gp.h) * wb / 2;
    const d = dist(gx, gy);
    if (d > NEAR + 1) solids.push({ d, draw: () => {
      ctx.globalAlpha = 0.14;
      prism(ctx, c, gx, gy, gp.h, meta.ego_length, meta.ego_width, 0.2, 1.45, pal.ego, 0.2, null);
      ctx.globalAlpha = 0.55;
      // Its outline on the ground, so the two cars can be told apart where
      // they overlap.
      const ring = new Path2D();
      const box = [[1, 1], [1, -1], [-1, -1], [-1, 1]].map(([a, b]) => {
        const hl = meta.ego_length / 2 * a, hwid = meta.ego_width / 2 * b;
        const ch2 = Math.cos(gp.h), sh2 = Math.sin(gp.h);
        toCam(c, gx + hl * ch2 - hwid * sh2, gy + hl * sh2 + hwid * ch2, 0.04, tmp);
        return tmp.slice();
      });
      addPoly(c, ring, box);
      ctx.strokeStyle = pal.ink3;
      ctx.lineWidth = 1.5 * dpr;
      ctx.setLineDash([6 * dpr, 4 * dpr]);
      ctx.stroke(ring);
      ctx.setLineDash([]);
      ctx.globalAlpha = 1;
    } });
  }
  const collided = tick >= m.firstCollisionTick;
  solids.push({ d: dist(ecx, ecy), draw: () => {
    if (collided) {
      const halo = new Path2D();
      const q: number[][] = [];
      for (let i = 0; i < 24; i++) {
        const a = (i / 24) * Math.PI * 2;
        toCam(c, ecx + Math.cos(a) * 4.2, ecy + Math.sin(a) * 3.4, 0.02, tmp);
        q.push(tmp.slice());
      }
      addPoly(c, halo, q);
      ctx.fillStyle = pal.stop;
      ctx.globalAlpha = 0.28;
      ctx.fill(halo);
      ctx.globalAlpha = 1;
    }
    const body = collided ? pal.stop : pal.ego;
    prism(ctx, c, ecx, ecy, ego.h, meta.ego_length, meta.ego_width, 0.22, 0.82, body, 0.4, null);
    prism(ctx, c, ecx - Math.cos(ego.h) * 0.45, ecy - Math.sin(ego.h) * 0.45, ego.h, meta.ego_length * 0.46,
          meta.ego_width * 0.8, 0.82, 1.28, pal.glass, 0.2, null, body);
  } });
  solids.sort((a, b) => b.d - a.d);
  for (const s of solids) s.draw();

  // Haze towards the horizon so distant geometry fades rather than ends.
  const horizon = c.cy - Math.tan(pitch) * c.f;
  const fog = ctx.createLinearGradient(0, Math.max(0, horizon), 0, H * 0.62);
  fog.addColorStop(0, pal.bg);
  fog.addColorStop(1, pal.bgClear);
  ctx.fillStyle = fog;
  ctx.fillRect(0, 0, W, H * 0.62);
  if (horizon > 0) {
    ctx.fillStyle = pal.bg;
    ctx.fillRect(0, 0, W, horizon);
  }
}
