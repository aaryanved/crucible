"""Convert nuPlan log databases into Crucible scenario packs.

    python pipelines/nuplan/convert.py --db-dir data/nuplan/db \
        --map data/nuplan/maps/us-nv-las-vegas-strip.gpkg --out data/suites/nuplan-200 --count 200

Each log is cut into 15 s windows sampled at 10 Hz (every other 20 Hz lidar
frame), starting every `--stride` samples (default 10 s, so consecutive
windows share 5 s). A window is kept if the ego moves at least
`--min-progress` metres. For each kept window:

* ego log: rear-axle pose, speed and longitudinal acceleration from ego_pose;
* agents: every tracked box within 60 m (at most 100) of the ego path, grouped by track;
  vehicles are reactive, everything else replays;
* map: lanes and lane connectors (baseline paths) within 150 m of the ego
  path, projected from WGS84 to UTM 11N and shifted to a local origin;
  neighbours from lane-group ordering, successors from connector topology;
* signals: traffic-light status per lane connector (green/yellow/red),
  one state per sample, carrying the last report forward, with the stop
  line's position along the connector from the map's stop polygons;
* category: the most frequent non-trivial scenario tag in the window.

Pack bytes are written with the FlatBuffers Python runtime using code
generated from engine/schema/scenario.fbs (see `make py-schema`).
"""

from __future__ import annotations

import argparse
import collections
import math
import os
import sqlite3
import struct
import sys

import flatbuffers
import numpy as np
from pyproj import Transformer

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "fbgen"))
from crucible.fb import Agent, Area, EgoState, Lane, Map, Scenario, Signal, Vec2  # noqa: E402
from crucible.fb import AgentState as FbAgentState  # noqa: E402

WINDOW = 151            # samples, 15 s at 10 Hz (--seconds changes it)
MAX_AGENTS = 100
EGO_LENGTH, EGO_WIDTH, EGO_WHEELBASE = 5.2, 2.3, 3.1


def extend_parked(seq):
    """Extend a track that never moved while observed back to the window start.

    Such a track is a parked car or a fixed object: it was already standing
    there before the logging car detected it. Without this a planner running
    ahead of the expert's timing meets parked cars that appear a few metres
    in front of it. It is not extended past its last sighting, since a car
    waiting at a light may since have driven off.
    """
    seen = [s for s in seq if s is not None]
    if not seen or seq[0] is not None or max(math.hypot(s[3], s[4]) for s in seen) >= 0.3:
        return seq
    first = next(i for i, s in enumerate(seq) if s is not None)
    return [seq[first][:3] + (0.0, 0.0)] * first + seq[first:]


def boxes_overlap(a, b) -> bool:
    """Separating-axis test for two oriented boxes (cx, cy, yaw, length, width)."""
    corners = []
    for cx, cy, yaw, ln, wd in (a, b):
        c, s = math.cos(yaw), math.sin(yaw)
        corners.append([(cx + c * dx - s * dy, cy + s * dx + c * dy)
                        for dx, dy in ((ln / 2, wd / 2), (ln / 2, -wd / 2), (-ln / 2, -wd / 2), (-ln / 2, wd / 2))])
    for yaw in (a[2], a[2] + math.pi / 2, b[2], b[2] + math.pi / 2):
        ax, ay = math.cos(yaw), math.sin(yaw)
        pa = [x * ax + y * ay for x, y in corners[0]]
        pb = [x * ax + y * ay for x, y in corners[1]]
        if max(pa) < min(pb) or max(pb) < min(pa):
            return False
    return True
LOG_DT_US = 100_000
FEET = 0.3048
DEFAULT_LIMIT = 13.4    # m/s when the map has no limit
CONNECTOR_WIDTH = 3.6
TRIVIAL_TAGS = {"stationary", "on_intersection", "on_pickup_dropoff", "medium_magnitude_speed",
                "low_magnitude_speed", "high_magnitude_speed", "stationary_in_traffic",
                "on_traffic_light_intersection", "on_all_way_stop_intersection", "on_stopline_traffic_light"}
CATEGORY_TYPE = {"vehicle": 0, "pedestrian": 1, "bicycle": 2}


# ---------------------------------------------------------------------------
# GeoPackage geometry
# ---------------------------------------------------------------------------

def gpkg_points(blob: bytes) -> list[tuple[float, float]]:
    """Decode a GeoPackage LINESTRING (optionally Z) into (lon, lat) pairs."""
    flags = blob[3]
    env = {0: 0, 1: 32, 2: 48, 3: 48, 4: 64}[(flags >> 1) & 7]
    wkb = blob[8 + env:]
    bo = "<" if wkb[0] == 1 else ">"
    gtype = struct.unpack(bo + "I", wkb[1:5])[0]
    dims = 3 if gtype in (1002, 0x80000002) else 2
    n = struct.unpack(bo + "I", wkb[5:9])[0]
    vals = struct.unpack(bo + "d" * (n * dims), wkb[9:9 + 8 * n * dims])
    return [(vals[i * dims], vals[i * dims + 1]) for i in range(n)]


def gpkg_polygon_ring(blob: bytes) -> list[tuple[float, float]]:
    """Exterior ring of a GeoPackage POLYGON as (lon, lat), unclosed."""
    flags = blob[3]
    env = {0: 0, 1: 32, 2: 48, 3: 48, 4: 64}[(flags >> 1) & 7]
    wkb = blob[8 + env:]
    bo = "<" if wkb[0] == 1 else ">"
    gtype = struct.unpack(bo + "I", wkb[1:5])[0]
    if gtype in (6, 1006, 0x80000006):  # MULTIPOLYGON: take its first polygon
        wkb = wkb[9:]
        bo = "<" if wkb[0] == 1 else ">"
        gtype = struct.unpack(bo + "I", wkb[1:5])[0]
    dims = 3 if gtype in (1003, 0x80000003) else 2
    n = struct.unpack(bo + "I", wkb[9:13])[0]
    vals = struct.unpack(bo + "d" * (n * dims), wkb[13:13 + 8 * n * dims])
    return [(vals[i * dims], vals[i * dims + 1]) for i in range(n - 1)]  # ring is closed: drop the repeat


def gpkg_polygon_centroid(blob: bytes) -> tuple[float, float]:
    """Mean of the exterior ring's vertices of a GeoPackage POLYGON (lon, lat)."""
    flags = blob[3]
    env = {0: 0, 1: 32, 2: 48, 3: 48, 4: 64}[(flags >> 1) & 7]
    wkb = blob[8 + env:]
    bo = "<" if wkb[0] == 1 else ">"
    gtype = struct.unpack(bo + "I", wkb[1:5])[0]
    dims = 3 if gtype in (1003, 0x80000003) else 2
    n = struct.unpack(bo + "I", wkb[9:13])[0]  # after ring count
    vals = struct.unpack(bo + "d" * (n * dims), wkb[13:13 + 8 * n * dims])
    xs = [vals[i * dims] for i in range(n - 1)]  # ring is closed: skip the repeat
    ys = [vals[i * dims + 1] for i in range(n - 1)]
    return sum(xs) / len(xs), sum(ys) / len(ys)


class NuplanMap:
    def __init__(self, path: str):
        con = sqlite3.connect(path)
        to_utm = Transformer.from_crs(4326, 32611, always_xy=True)
        self.paths: dict[tuple[str, int], np.ndarray] = {}
        for geom, lane_fid, conn_fid in con.execute(
                "select geom, lane_fid, lane_connector_fid from baseline_paths"):
            pts = gpkg_points(geom)
            xs, ys = to_utm.transform([p[0] for p in pts], [p[1] for p in pts])
            arr = np.column_stack([xs, ys])
            if lane_fid not in (None, ""):
                self.paths[("lane", int(lane_fid))] = arr
            elif conn_fid not in (None, ""):
                self.paths[("conn", int(conn_fid))] = arr
        self.lane_info = {}
        for fid, group, index, width, limit in con.execute(
                "select lane_fid, lane_group_fid, lane_index, width, speed_limit_mps from lanes_polygons"):
            self.lane_info[int(fid)] = (int(group), int(index), (width or 12) * FEET, limit or DEFAULT_LIMIT)
        self.connectors = {}
        stop_lines = {}
        for fid, geom in con.execute("select fid, geom from stop_polygons"):
            lon, lat = gpkg_polygon_centroid(geom)
            stop_lines[int(fid)] = to_utm.transform(lon, lat)
        # Ground that is drivable but not a lane: car parks, pickup zones and
        # junction interiors. Without them, manoeuvres there count as
        # off-road, which is most of what the logs do at a pickup point.
        self.areas: list[tuple[int, np.ndarray]] = []
        for kind, table in ((1, "carpark_areas"), (0, "generic_drivable_areas"), (2, "intersections")):
            for (geom,) in con.execute(f"select geom from {table}"):
                ring = gpkg_polygon_ring(geom)
                if len(ring) < 3:
                    continue
                xs, ys = to_utm.transform([p[0] for p in ring], [p[1] for p in ring])
                self.areas.append((kind, np.column_stack([xs, ys])))
        self.area_bbox = np.array([[a[:, 0].min(), a[:, 1].min(), a[:, 0].max(), a[:, 1].max()]
                                   for _, a in self.areas]) if self.areas else np.zeros((0, 4))
        # Where each signalled connector's stop line sits along it (metres).
        self.stop_s: dict[int, float] = {}
        for fid, exit_lane, entry_lane, limit, stops in con.execute(
                "select fid, exit_lane_fid, entry_lane_fid, speed_limit_mps, traffic_light_stop_line_fids "
                "from lane_connectors"):
            self.connectors[int(fid)] = (int(exit_lane), int(entry_lane), limit or DEFAULT_LIMIT)
            path = self.paths.get(("conn", int(fid)))
            pts = [stop_lines[int(t)] for t in (stops or "").split(",") if t.strip().isdigit() and int(t) in stop_lines]
            if path is not None and pts:
                seg = np.hypot(*np.diff(path, axis=0).T)
                cum = np.concatenate([[0.0], np.cumsum(seg)])
                best = min(pts, key=lambda p: ((path - p) ** 2).sum(1).min())
                i = int(((path - best) ** 2).sum(1).argmin())
                self.stop_s[int(fid)] = float(cum[i])
        self.keys = list(self.paths.keys())
        # Coarse index: bounding boxes for cropping.
        self.bbox = np.array([[p[:, 0].min(), p[:, 1].min(), p[:, 0].max(), p[:, 1].max()]
                              for p in (self.paths[k] for k in self.keys)])

    def crop_areas(self, xs: np.ndarray, ys: np.ndarray, radius: float) -> list[tuple[int, np.ndarray]]:
        if not self.areas:
            return []
        x0, y0, x1, y1 = xs.min() - radius, ys.min() - radius, xs.max() + radius, ys.max() + radius
        m = ((self.area_bbox[:, 2] >= x0) & (self.area_bbox[:, 0] <= x1)
             & (self.area_bbox[:, 3] >= y0) & (self.area_bbox[:, 1] <= y1))
        return [self.areas[i] for i in np.nonzero(m)[0]]

    def crop(self, xs: np.ndarray, ys: np.ndarray, radius: float) -> list[tuple[str, int]]:
        x0, y0, x1, y1 = xs.min() - radius, ys.min() - radius, xs.max() + radius, ys.max() + radius
        m = (self.bbox[:, 2] >= x0) & (self.bbox[:, 0] <= x1) & (self.bbox[:, 3] >= y0) & (self.bbox[:, 1] <= y1)
        cand = [self.keys[i] for i in np.nonzero(m)[0]]
        sample = np.column_stack([xs[::10], ys[::10]])
        keep = []
        for k in cand:
            p = self.paths[k]
            d2 = ((p[:, None, :] - sample[None, :, :]) ** 2).sum(-1)
            if d2.min() <= radius * radius:
                keep.append(k)
        return keep


# ---------------------------------------------------------------------------
# Log database
# ---------------------------------------------------------------------------

def quat_yaw(qw, qx, qy, qz):
    return math.atan2(2.0 * (qw * qz + qx * qy), 1.0 - 2.0 * (qy * qy + qz * qz))


def load_log(path: str):
    con = sqlite3.connect(path)
    frames = con.execute(
        "select lp.token, lp.timestamp, ep.x, ep.y, ep.qw, ep.qx, ep.qy, ep.qz, ep.vx, ep.vy, ep.acceleration_x "
        "from lidar_pc lp join ego_pose ep on ep.token = lp.ego_pose_token order by lp.timestamp").fetchall()
    frames = frames[::2]  # 20 Hz -> 10 Hz
    cats = {tok: name for tok, name in con.execute("select token, name from category")}
    tracks = {tok: (cats[cat], w, l) for tok, cat, w, l in con.execute(
        "select token, category_token, width, length from track")}
    return con, frames, tracks


def window_boxes(con, tokens):
    q = ",".join("?" * len(tokens))
    rows = con.execute(
        f"select lidar_pc_token, track_token, x, y, yaw, vx, vy from lidar_box where lidar_pc_token in ({q})",
        tokens).fetchall()
    by_frame = collections.defaultdict(list)
    for r in rows:
        by_frame[r[0]].append(r[1:])
    return by_frame


SIGNAL = {"green": 1, "yellow": 2, "red": 3}


def window_signals(con, tokens, id_of, stop_s_of) -> list[tuple[int, list[int], float]]:
    """Per signalled lane connector in the crop, one state per sample.
    nuPlan reports statuses per lidar frame; a missing report carries the
    last known state forward (unknown before the first report)."""
    q = ",".join("?" * len(tokens))
    index = {t: i for i, t in enumerate(tokens)}
    seen: dict[int, list[int]] = {}
    stop_s: dict[int, float] = {}
    for tok, conn, status in con.execute(
            f"select lidar_pc_token, lane_connector_id, status from traffic_light_status where lidar_pc_token in ({q})",
            tokens):
        lid = id_of.get(("conn", int(conn)))
        if lid is None or status not in SIGNAL:
            continue
        seen.setdefault(lid, [0] * len(tokens))[index[tok]] = SIGNAL[status]
        stop_s[lid] = stop_s_of.get(int(conn), 0.0)
    out = []
    for lid in sorted(seen):
        st, last = seen[lid], 0
        for i, v in enumerate(st):
            last = v or last
            st[i] = last
        out.append((lid, st, stop_s[lid]))
    return out


def window_category(con, tokens) -> str:
    q = ",".join("?" * len(tokens))
    counts = collections.Counter(t for (t,) in con.execute(
        f"select type from scenario_tag where lidar_pc_token in ({q})", tokens))
    for tag, _ in counts.most_common():
        if tag not in TRIVIAL_TAGS:
            return tag
    return counts.most_common(1)[0][0] if counts else "unlabeled"


# ---------------------------------------------------------------------------
# Pack writing
# ---------------------------------------------------------------------------

def lane_neighbours(nmap: NuplanMap, keys, id_of):
    """left/right neighbours for lanes in the same lane group, by geometry."""
    groups = collections.defaultdict(list)
    for k in keys:
        if k[0] == "lane" and k[1] in nmap.lane_info:
            groups[nmap.lane_info[k[1]][0]].append(k)
    left, right = {}, {}
    for members in groups.values():
        members.sort(key=lambda k: nmap.lane_info[k[1]][1])
        for a, b in zip(members, members[1:]):
            pa, pb = nmap.paths[a], nmap.paths[b]
            i = len(pa) // 2
            j = min(len(pa) - 1, i + 1)
            dx, dy = pa[j] - pa[i - 1 if i > 0 else 0]
            mid_b = pb[len(pb) // 2]
            cross = dx * (mid_b[1] - pa[i][1]) - dy * (mid_b[0] - pa[i][0])
            if cross > 0:
                left[id_of[a]], right[id_of[b]] = id_of[b], id_of[a]
            else:
                right[id_of[a]], left[id_of[b]] = id_of[b], id_of[a]
    return left, right


def build_pack(sid, category, seed, ego, agents, lanes, signals=(), areas=()) -> bytes:
    b = flatbuffers.Builder(1 << 16)

    lane_offsets = []
    for ln in lanes:
        Lane.StartCenterlineVector(b, len(ln["pts"]))
        for x, y in reversed(ln["pts"]):
            Vec2.CreateVec2(b, x, y)
        cl = b.EndVector()
        Lane.StartSuccessorsVector(b, len(ln["succ"]))
        for s in reversed(ln["succ"]):
            b.PrependInt32(s)
        succ = b.EndVector()
        Lane.Start(b)
        Lane.AddId(b, ln["id"])
        Lane.AddCenterline(b, cl)
        Lane.AddWidth(b, ln["width"])
        Lane.AddSpeedLimit(b, ln["limit"])
        Lane.AddLeftNeighbor(b, ln["left"])
        Lane.AddRightNeighbor(b, ln["right"])
        Lane.AddSuccessors(b, succ)
        lane_offsets.append(Lane.End(b))
    area_offsets = []
    for kind, ring in areas:
        Area.StartBoundaryVector(b, len(ring))
        for x, y in reversed(ring):
            Vec2.CreateVec2(b, x, y)
        boundary = b.EndVector()
        Area.Start(b)
        Area.AddBoundary(b, boundary)
        Area.AddKind(b, kind)
        area_offsets.append(Area.End(b))
    Map.StartAreasVector(b, len(area_offsets))
    for o in reversed(area_offsets):
        b.PrependUOffsetTRelative(o)
    areas_vec = b.EndVector()
    Map.StartLanesVector(b, len(lane_offsets))
    for o in reversed(lane_offsets):
        b.PrependUOffsetTRelative(o)
    lanes_vec = b.EndVector()
    Map.Start(b)
    Map.AddLanes(b, lanes_vec)
    Map.AddAreas(b, areas_vec)
    map_off = Map.End(b)

    agent_offsets = []
    for ag in agents:
        Agent.StartStatesVector(b, len(ag["states"]))
        for st in reversed(ag["states"]):
            FbAgentState.CreateAgentState(b, *st)
        states = b.EndVector()
        Agent.Start(b)
        Agent.AddId(b, ag["id"])
        Agent.AddType(b, ag["type"])
        Agent.AddLength(b, ag["length"])
        Agent.AddWidth(b, ag["width"])
        Agent.AddStates(b, states)
        Agent.AddReactive(b, ag["reactive"])
        agent_offsets.append(Agent.End(b))
    Scenario.StartAgentsVector(b, len(agent_offsets))
    for o in reversed(agent_offsets):
        b.PrependUOffsetTRelative(o)
    agents_vec = b.EndVector()

    sig_offsets = []
    for lid, states, stop_s in signals:
        Signal.StartStatesVector(b, len(states))
        for v in reversed(states):
            b.PrependUint8(v)
        sv = b.EndVector()
        Signal.Start(b)
        Signal.AddLane(b, lid)
        Signal.AddStates(b, sv)
        Signal.AddStopS(b, stop_s)
        sig_offsets.append(Signal.End(b))
    Scenario.StartSignalsVector(b, len(sig_offsets))
    for o in reversed(sig_offsets):
        b.PrependUOffsetTRelative(o)
    signals_vec = b.EndVector()

    Scenario.StartEgoLogVector(b, len(ego["states"]))
    for st in reversed(ego["states"]):
        EgoState.CreateEgoState(b, *st)
    ego_vec = b.EndVector()
    Scenario.StartEgoRouteVector(b, len(ego["route"]))
    for r in reversed(ego["route"]):
        b.PrependInt32(r)
    route_vec = b.EndVector()

    id_s, cat_s, src_s = b.CreateString(sid), b.CreateString(category), b.CreateString("nuplan")
    Scenario.Start(b)
    Scenario.AddId(b, id_s)
    Scenario.AddCategory(b, cat_s)
    Scenario.AddSource(b, src_s)
    Scenario.AddSeed(b, seed)
    Scenario.AddLogDtUs(b, LOG_DT_US)
    Scenario.AddDurationUs(b, (WINDOW - 1) * LOG_DT_US)
    Scenario.AddMap(b, map_off)
    Scenario.AddEgoLength(b, EGO_LENGTH)
    Scenario.AddEgoWidth(b, EGO_WIDTH)
    Scenario.AddEgoWheelbase(b, EGO_WHEELBASE)
    Scenario.AddEgoLog(b, ego_vec)
    Scenario.AddEgoRoute(b, route_vec)
    Scenario.AddAgents(b, agents_vec)
    Scenario.AddSignals(b, signals_vec)
    root = Scenario.End(b)
    b.Finish(root, file_identifier=b"CRSC")
    return bytes(b.Output())


def convert_window(nmap, con, tracks, frames, log_name, start, seed):
    win = frames[start:start + WINDOW]
    tokens = [f[0] for f in win]
    ex = np.array([f[2] for f in win])
    ey = np.array([f[3] for f in win])
    ox, oy = round(float(ex[0])), round(float(ey[0]))

    keys = nmap.crop(ex, ey, 150.0)
    if not keys:
        return None
    id_of = {k: i for i, k in enumerate(sorted(keys))}
    left, right = lane_neighbours(nmap, keys, id_of)
    lanes = []
    for k in sorted(keys):
        pts = nmap.paths[k]
        # Drop duplicate consecutive points; the engine needs non-degenerate segments.
        keep = [0] + [i for i in range(1, len(pts)) if np.hypot(*(pts[i] - pts[i - 1])) > 0.05]
        pts = pts[keep]
        if len(pts) < 2:
            continue
        if k[0] == "lane":
            _, _, width, limit = nmap.lane_info.get(k[1], (0, 0, CONNECTOR_WIDTH, DEFAULT_LIMIT))
            succ = [id_of[("conn", c)] for c, (ex_l, _, _) in nmap.connectors.items()
                    if ex_l == k[1] and ("conn", c) in id_of]
        else:
            width = CONNECTOR_WIDTH
            ex_l, en_l, limit = nmap.connectors[k[1]]
            succ = [id_of[("lane", en_l)]] if ("lane", en_l) in id_of else []
        i = id_of[k]
        lanes.append({"id": i, "pts": [(float(x - ox), float(y - oy)) for x, y in pts], "width": float(width),
                      "limit": float(limit), "left": left.get(i, -1), "right": right.get(i, -1), "succ": sorted(succ)})

    # Drivable polygons near the drive, in the same local frame as the lanes.
    areas = []
    for kind, ring in nmap.crop_areas(ex, ey, 120.0):
        pts = [(float(x - ox), float(y - oy)) for x, y in ring]
        if len(pts) >= 3:
            areas.append((kind, pts))

    ego_states = []
    for f in win:
        yaw = quat_yaw(*f[4:8])
        ego_states.append((f[2] - ox, f[3] - oy, yaw, math.hypot(f[8], f[9]), f[10], 0.0))

    # Ego box centre: the logged pose is the rear axle.
    ego_box = [(x + (EGO_WHEELBASE / 2) * math.cos(h), y + (EGO_WHEELBASE / 2) * math.sin(h), h, EGO_LENGTH, EGO_WIDTH)
               for x, y, h, *_ in ego_states]
    boxes = window_boxes(con, tokens)
    per_track = collections.defaultdict(lambda: [None] * WINDOW)
    for i, tok in enumerate(tokens):
        for track, x, y, yaw, vx, vy in boxes.get(tok, []):
            per_track[track][i] = (x - ox, y - oy, yaw, vx, vy)
    agents = []
    for track in sorted(per_track):
        cat, width, length = tracks[track]
        seq = per_track[track]
        seq = extend_parked(seq)
        pts = np.array([[s[0], s[1]] for s in seq if s is not None])
        near = np.min(((pts[:, None, :] - np.column_stack([ex - ox, ey - oy])[None, ::5, :]) ** 2).sum(-1))
        if near > 60.0 ** 2:
            continue
        # A track that overlaps the logged ego at the same instant is a labelling
        # artefact (often the ego itself, or a box drawn around a parked
        # vehicle the ego is beside); it would collide with any planner at t=0.
        if any(boxes_overlap(ego_box[i], (s[0], s[1], s[2], length, width)) for i, s in enumerate(seq)
               if s is not None and abs(s[0] - ego_box[i][0]) < 8.0 and abs(s[1] - ego_box[i][1]) < 8.0):
            continue
        typ = CATEGORY_TYPE.get(cat, 3)
        states = [(s[0], s[1], s[2], s[3], s[4], True) if s is not None else (0.0, 0.0, 0.0, 0.0, 0.0, False)
                  for s in seq]
        agents.append({"id": len(agents) + 1, "type": typ, "length": float(length), "width": float(width),
                       "states": states, "reactive": typ == 0, "near": float(near)})
    if len(agents) > MAX_AGENTS:  # keep those with the closest approach to the ego path
        keep = sorted(agents, key=lambda a: (a["near"], a["id"]))[:MAX_AGENTS]
        agents = sorted(keep, key=lambda a: a["id"])

    # Route: lanes the ego actually drove, by nearest centreline point.
    route = []
    for x, y, *_ in ego_states[::5]:
        best, best_d = -1, 1e18
        for ln in lanes:
            p = np.asarray(ln["pts"])
            d = ((p - (x, y)) ** 2).sum(1).min()
            if d < best_d:
                best, best_d = ln["id"], d
        if best >= 0 and (not route or route[-1] != best):
            route.append(best)

    category = window_category(con, tokens)
    signals = window_signals(con, tokens, id_of, nmap.stop_s)
    prefix = "nup" if WINDOW == 151 else f"nup{(WINDOW - 1) // 10}s"
    sid = f"{prefix}-{log_name[:19].replace('.', '')}-{start:05d}"
    return sid, category, build_pack(sid, category, seed, {"states": ego_states, "route": route}, agents, lanes,
                                     signals, areas)


def log_skip(db: str, location: str) -> None:
    print(f"skip {db}: {location} (map is Las Vegas)", flush=True)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--db-dir", required=True)
    ap.add_argument("--map", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--count", type=int, default=200)
    ap.add_argument("--min-progress", type=float, default=15.0)
    ap.add_argument("--stride", type=int, default=100, help="window start spacing in 10 Hz samples")
    ap.add_argument("--seconds", type=int, default=15, help="scenario length")
    ap.add_argument("--max-agents", type=int, default=100)
    args = ap.parse_args()
    global WINDOW, MAX_AGENTS
    WINDOW = args.seconds * 10 + 1
    MAX_AGENTS = args.max_agents
    os.makedirs(args.out, exist_ok=True)
    nmap = NuplanMap(args.map)
    written = []
    for db in sorted(os.listdir(args.db_dir)):
        if not db.endswith(".db") or len(written) >= args.count:
            continue
        con, frames, tracks = load_log(os.path.join(args.db_dir, db))
        (location,) = con.execute("select location from log").fetchone()
        if location != "las_vegas":
            log_skip(db, location)
            continue
        log_name = db[:-3]
        for start in range(0, len(frames) - WINDOW, args.stride):
            if len(written) >= args.count:
                break
            win = frames[start:start + WINDOW]
            path = sum(math.hypot(b[2] - a[2], b[3] - a[3]) for a, b in zip(win, win[1:]))
            if path < args.min_progress:
                continue
            res = convert_window(nmap, con, tracks, frames, log_name, start, seed=len(written))
            if res is None:
                continue
            sid, category, data = res
            with open(os.path.join(args.out, sid + ".crsc"), "wb") as f:
                f.write(data)
            written.append(sid)
            print(f"{sid} {category} {len(data) // 1024} KiB", flush=True)
    with open(os.path.join(args.out, "manifest.txt"), "w") as f:
        f.writelines(s + ".crsc\n" for s in written)
    print(f"wrote {len(written)} scenarios to {args.out}")


if __name__ == "__main__":
    main()
