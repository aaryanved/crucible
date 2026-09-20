#include "crucible/simulator.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "crucible/agents.hpp"
#include "crucible/clock.hpp"
#include "crucible/dmath.hpp"
#include "crucible/trace.hpp"

namespace crucible {

namespace dm = dmath;

const char* to_string(MissPolicy p) {
  switch (p) {
    case MissPolicy::ReuseLast: return "reuse_last";
    case MissPolicy::Hold: return "hold";
    case MissPolicy::Fallback: return "fallback_controller";
  }
  return "?";
}

bool parse_miss_policy(const std::string& s, MissPolicy& out) {
  if (s == "reuse_last") out = MissPolicy::ReuseLast;
  else if (s == "hold") out = MissPolicy::Hold;
  else if (s == "fallback_controller" || s == "fallback") out = MissPolicy::Fallback;
  else return false;
  return true;
}

namespace {

enum class Mode : uint8_t { Track = 0, ReuseLast = 1, Hold = 2, Fallback = 3 };

struct Candidate {
  double d2;
  int32_t idx;
};

void build_observation(const Scenario& sc, const EgoState& ego, const AgentSim& agents, uint64_t seq,
                       int64_t t_us, int64_t budget_us, Candidate* scratch, sdk::Observation& obs) {
  obs.seq = seq;
  obs.sim_time_us = t_us;
  obs.budget_us = budget_us;
  obs.ego = {ego.x, ego.y, ego.heading, ego.v, ego.a, ego.steer};
  int32_t n = 0;
  for (int32_t i = 0; i < agents.size(); ++i) {
    const AgentRuntime& a = agents[i];
    if (!a.st.valid) continue;
    const double dx = a.st.x - ego.x, dy = a.st.y - ego.y;
    scratch[n++] = {dx * dx + dy * dy, i};
  }
  // Nearest kMaxAgents, ties by agent index (i.e. id order).
  const int32_t keep = n < sdk::kMaxAgents ? n : sdk::kMaxAgents;
  std::partial_sort(scratch, scratch + keep, scratch + n, [](const Candidate& a, const Candidate& b) {
    return a.d2 < b.d2 || (a.d2 == b.d2 && a.idx < b.idx);
  });
  std::sort(scratch, scratch + keep, [](const Candidate& a, const Candidate& b) { return a.idx < b.idx; });
  obs.num_agents = keep;
  obs._pad = 0;
  for (int32_t j = 0; j < keep; ++j) {
    const AgentRuntime& a = agents[scratch[j].idx];
    sdk::AgentObs& o = obs.agents[j];
    o.id = a.id;
    o.type = static_cast<int32_t>(a.type);
    o.x = a.st.x; o.y = a.st.y; o.heading = a.st.heading;
    o.vx = a.st.vx; o.vy = a.st.vy;
    o.length = a.length; o.width = a.width;
  }
  // Signals with a known state, nearest stop lines first (ties by lane id),
  // then reported in ascending lane order.
  struct Sig { double d2; int32_t lane; int32_t state; double stop_s; };
  Sig sig[512];
  int32_t ns = 0;
  for (const SignalTrack& t : sc.signals) {
    const int32_t st = sc.signal_state(t.lane, t_us);
    const Lane* l = sc.map.lane(t.lane);
    if (!st || !l || ns == 512) continue;
    double sx, sy, sh;
    sc.map.eval(t.lane, t.stop_s, 0.0, sx, sy, sh);
    const double dx = sx - ego.x, dy = sy - ego.y;
    sig[ns++] = {dx * dx + dy * dy, t.lane, st, t.stop_s};
  }
  const int32_t keep_s = ns < sdk::kMaxSignals ? ns : sdk::kMaxSignals;
  std::partial_sort(sig, sig + keep_s, sig + ns,
                    [](const Sig& a, const Sig& b) { return a.d2 < b.d2 || (a.d2 == b.d2 && a.lane < b.lane); });
  std::sort(sig, sig + keep_s, [](const Sig& a, const Sig& b) { return a.lane < b.lane; });
  obs.num_signals = keep_s;
  obs._pad2 = 0;
  for (int32_t j = 0; j < keep_s; ++j) obs.signals[j] = {sig[j].lane, sig[j].state, sig[j].stop_s};
}

// Drop and jitter observed agents. Dropped agents are removed by compacting
// the array, so the planner sees a genuinely shorter list.
void perturb_observation(const SimConfig& cfg, sdk::Observation& obs) {
  Rng rng(mix_seed(mix_seed(cfg.seed, 0x7e57ULL), obs.seq));
  int32_t w = 0;
  for (int32_t r = 0; r < obs.num_agents; ++r) {
    if (rng.uniform() < cfg.perturb_dropout) continue;
    sdk::AgentObs a = obs.agents[r];
    if (cfg.perturb_pos_noise > 0.0) {
      a.x += cfg.perturb_pos_noise * rng.normal();
      a.y += cfg.perturb_pos_noise * rng.normal();
    }
    obs.agents[w++] = a;
  }
  obs.num_agents = w;
}

void hash_state(Fingerprint& fp, int64_t k, const EgoState& e, const AgentSim& agents, uint8_t mode) {
  fp.add_i64(k);
  fp.add(e.x); fp.add(e.y); fp.add(e.heading); fp.add(e.v); fp.add(e.a); fp.add(e.steer);
  fp.add_u64(mode);
  for (int32_t i = 0; i < agents.size(); ++i) {
    const AgentState& s = agents[i].st;
    if (!s.valid) { fp.add_u64(0xdead); continue; }
    fp.add(s.x); fp.add(s.y); fp.add(s.heading); fp.add(s.vx); fp.add(s.vy);
  }
}

std::string escape(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '"' || c == '\\') o += '\\';
    o += c;
  }
  return o;
}

}  // namespace

RunResult simulate(const Scenario& sc, PlannerEndpoint& planner, const SimConfig& cfg) {
  const auto wall0 = std::chrono::steady_clock::now();
  RunResult res;
  res.scenario_id = sc.id;
  res.planner = planner.name();

  // One arena for every per-run buffer; the tick loop below never allocates
  // (the trace buffer and latency vectors are reserved up front).
  const size_t n_agents = sc.agents.size();
  Arena big(sizeof(sdk::Observation) + 35 * sizeof(sdk::Trajectory) + n_agents * (sizeof(AgentRuntime) + 256) +
            sc.map.lanes().size() * (n_agents + 1) * 64 + n_agents * sc.ego_log.size() * 8 + (1 << 16));

  AgentSimConfig acfg;
  acfg.reactive = cfg.reactive_agents;
  acfg.seed = cfg.seed;
  AgentSim agents(sc, acfg, big);
  MetricsAccumulator metrics(sc, big);
  auto* obs = big.alloc_array<sdk::Observation>(1);
  auto* pending = big.alloc_array<sdk::Trajectory>(1);
  // Plans accepted but not yet in effect. More than one can be in flight
  // when an extra actuation latency exceeds the planning period.
  constexpr int kInFlight = 32;
  auto* inflight = big.alloc_array<sdk::Trajectory>(kInFlight);
  auto* inflight_apply = big.alloc_array<int64_t>(kInFlight);
  auto* inflight_t0 = big.alloc_array<int64_t>(kInFlight);
  int inflight_head = 0, inflight_n = 0;
  auto* active = big.alloc_array<sdk::Trajectory>(1);
  auto* scratch = big.alloc_array<Candidate>(n_agents > 0 ? n_agents : 1);

  const BicycleModel model(sc.ego_wheelbase);
  VirtualClock clock;
  int64_t n_ticks = sc.duration_us / kTickUs;
  if (cfg.max_ticks >= 0 && cfg.max_ticks < n_ticks) n_ticks = cfg.max_ticks;
  const int64_t plan_every = std::max<int64_t>(1, cfg.plan_period_us / kTickUs);
  const int64_t deadline_ticks = std::max<int64_t>(1, cfg.budget_us / kTickUs);
  const int64_t budget_ns = cfg.budget_us * 1000;
  res.latency_ticks.reserve(static_cast<size_t>(n_ticks / plan_every + 2));
  res.latency_ns.reserve(static_cast<size_t>(n_ticks / plan_every + 2));

  std::string meta;
  std::unique_ptr<TraceWriter> trace;
  if (cfg.record_trace) {
    char buf[1024];
    std::snprintf(buf, sizeof buf,
                  "{\"scenario_id\":\"%s\",\"category\":\"%s\",\"planner\":\"%s\",\"tick_us\":%lld,"
                  "\"plan_period_us\":%lld,\"budget_us\":%lld,\"miss_policy\":\"%s\",\"reactive\":%s,\"seed\":%llu,"
                  "\"n_ticks\":%lld,\"ego_length\":%.3f,\"ego_width\":%.3f,\"ego_wheelbase\":%.3f,\"agents\":[",
                  escape(sc.id).c_str(), escape(sc.category).c_str(), escape(planner.name()).c_str(),
                  static_cast<long long>(kTickUs), static_cast<long long>(cfg.plan_period_us),
                  static_cast<long long>(cfg.budget_us), to_string(cfg.miss_policy),
                  cfg.reactive_agents ? "true" : "false", static_cast<unsigned long long>(cfg.seed),
                  static_cast<long long>(n_ticks), sc.ego_length, sc.ego_width, sc.ego_wheelbase);
    meta = buf;
    for (size_t i = 0; i < n_agents; ++i) {
      std::snprintf(buf, sizeof buf, "%s{\"id\":%d,\"type\":%d,\"length\":%.2f,\"width\":%.2f}", i ? "," : "",
                    sc.agents[i].id, static_cast<int>(sc.agents[i].type), sc.agents[i].length, sc.agents[i].width);
      meta += buf;
    }
    meta += "],\"expert\":[";
    for (size_t i = 0; i < sc.ego_log.size(); ++i) {
      std::snprintf(buf, sizeof buf, "%s[%.2f,%.2f]", i ? "," : "", sc.ego_log[i].x, sc.ego_log[i].y);
      meta += buf;
    }
    meta += "],\"signals\":[";
    for (size_t i = 0; i < sc.signals.size(); ++i) {
      meta += (i ? ",{\"lane\":" : "{\"lane\":") + std::to_string(sc.signals[i].lane) + ",\"s\":\"";
      for (uint8_t v : sc.signals[i].states) meta += static_cast<char>('0' + v);
      std::snprintf(buf, sizeof buf, "\",\"stop\":%.2f}", sc.signals[i].stop_s);
      meta += buf;
    }
    meta += "],\"lanes\":" + map_json(sc.map) + ",\"areas\":" + areas_json(sc.map) + "}";
    trace = std::make_unique<TraceWriter>(sc, meta, n_ticks);
  }

  sdk::EpisodeContext ctx{};
  std::snprintf(ctx.scenario_id, sizeof ctx.scenario_id, "%s", sc.id.c_str());
  std::snprintf(ctx.pack_path, sizeof ctx.pack_path, "%s", sc.pack_path.c_str());
  ctx.ego_length = sc.ego_length;
  ctx.ego_width = sc.ego_width;
  ctx.ego_wheelbase = sc.ego_wheelbase;
  ctx.seed = cfg.seed;
  ctx.budget_us = cfg.budget_us;
  planner.reset(ctx);

  // Initial state from the log.
  EgoState ego;
  {
    const auto& e0 = sc.ego_log.front();
    ego = {e0.x, e0.y, e0.heading, e0.v, 0.0, 0.0};
  }
  agents.init_states();

  // No trajectory until the first plan lands (one tick after k = 0); the
  // vehicle coasts at its logged initial speed until then.
  active->num_points = 0;
  int64_t active_t0_us = 0;
  bool have_active = false;
  int64_t miss_fire_tick = -1;
  int64_t busy_until_tick = 0;
  Mode mode = Mode::Track;
  EgoCommand last_cmd{};
  uint64_t seq = 0;
  size_t replay_idx = 0;
  Fingerprint fp;
  bool fault = false;

  if (cfg.loop_probe) cfg.loop_probe(true);
  for (int64_t k = 0; k < n_ticks; ++k) {
    const int64_t t_us = clock.now_us();

    // ---- planning ----------------------------------------------------------
    if (fault && k % plan_every == 0) {
      // A dead planner misses every remaining cycle.
      metrics.record_plan_cycle(true);
      res.latency_ticks.push_back(0);
    }
    if (!fault && k % plan_every == 0) {
      const bool replaying = replay_idx < cfg.latency_replay.size();
      const int32_t rec = replaying ? cfg.latency_replay[replay_idx++] : 1;
      if (k < busy_until_tick) {
        // Planner still (virtually) busy with the previous request.
        metrics.record_plan_cycle(true);
        res.latency_ticks.push_back(0);
        res.latency_ns.push_back(-1);
        if (trace) trace->plan(static_cast<int32_t>(k), -1, -1, static_cast<uint8_t>(PlanOutcome::Skipped), *pending);
        if (miss_fire_tick < 0) miss_fire_tick = k + deadline_ticks;
      } else {
        ++seq;
        build_observation(sc, ego, agents, seq, t_us, cfg.budget_us, scratch, *obs);
        if (cfg.perturb_dropout > 0.0 || cfg.perturb_pos_noise > 0.0) perturb_observation(cfg, *obs);
        pending->num_points = 0;
        PlanResult pr = planner.plan(*obs, *pending, budget_ns);
        if (pr.outcome == PlanOutcome::OnTime && pending->seq != seq) pr.outcome = PlanOutcome::Crashed;
        // Wall-clock time decides only on-time versus late. An on-time output
        // is accepted at the next tick boundary; a late one keeps the planner
        // busy for the ticks it actually consumed.
        bool on_time = pr.outcome == PlanOutcome::OnTime && pr.elapsed_ns <= budget_ns;
        int64_t lat_ticks = on_time ? 1 : clock.ticks_for_ns(pr.elapsed_ns);
        if (!on_time && lat_ticks <= deadline_ticks) lat_ticks = deadline_ticks + 1;
        if (replaying && (pr.outcome == PlanOutcome::OnTime || pr.outcome == PlanOutcome::Late)) {
          // Reproduce the recorded timing instead of the measured one.
          on_time = rec > 0;
          lat_ticks = rec > 0 ? rec : -rec;
        }
        res.latency_ns.push_back(pr.elapsed_ns);
        if (pr.outcome == PlanOutcome::Timeout || pr.outcome == PlanOutcome::Crashed || pr.outcome == PlanOutcome::Oom) {
          res.fault = pr.outcome == PlanOutcome::Timeout ? "planner_timeout"
                      : pr.outcome == PlanOutcome::Oom   ? "planner_oom"
                                                         : "planner_crash";
          fault = true;
          on_time = false;
        }
        metrics.record_plan_cycle(!on_time);
        if (on_time) {
          res.latency_ticks.push_back(static_cast<int32_t>(lat_ticks));
          const int64_t apply = k + lat_ticks + cfg.perturb_latency_us / kTickUs;
          if (inflight_n < kInFlight) {
            const int slot = (inflight_head + inflight_n) % kInFlight;
            std::memcpy(&inflight[slot], pending, sizeof(sdk::Trajectory));
            inflight_apply[slot] = apply;
            inflight_t0[slot] = t_us;
            ++inflight_n;
          }
          busy_until_tick = k + lat_ticks;
          if (trace) trace->plan(static_cast<int32_t>(k), static_cast<int32_t>(apply), pr.elapsed_ns, 0, *pending);
        } else {
          // A late planner keeps its core busy for as long as it actually ran.
          const int64_t busy = lat_ticks > deadline_ticks ? lat_ticks : deadline_ticks + 1;
          res.latency_ticks.push_back(-static_cast<int32_t>(busy));
          busy_until_tick = k + busy;
          if (miss_fire_tick < 0) miss_fire_tick = k + deadline_ticks;
          if (trace)
            trace->plan(static_cast<int32_t>(k), -1, pr.elapsed_ns, static_cast<uint8_t>(pr.outcome), *pending);
        }
      }
    }

    // ---- decision switching ------------------------------------------------
    bool applied = false;
    while (inflight_n > 0 && inflight_apply[inflight_head] <= k) {
      std::memcpy(active, &inflight[inflight_head], sizeof(sdk::Trajectory));
      active_t0_us = inflight_t0[inflight_head];
      inflight_head = (inflight_head + 1) % kInFlight;
      --inflight_n;
      applied = true;
    }
    if (applied) {
      have_active = true;
      miss_fire_tick = -1;
      if (mode != Mode::Track && trace) trace->mode(static_cast<int32_t>(k), 0);
      mode = Mode::Track;
    }
    if (miss_fire_tick >= 0 && k >= miss_fire_tick && mode == Mode::Track) {
      switch (cfg.miss_policy) {
        case MissPolicy::ReuseLast: mode = Mode::ReuseLast; break;
        case MissPolicy::Hold: mode = Mode::Hold; break;
        case MissPolicy::Fallback: mode = Mode::Fallback; break;
      }
      if (trace) trace->mode(static_cast<int32_t>(k), static_cast<uint8_t>(mode));
    }
    if (fault && mode != Mode::Fallback) {
      mode = Mode::Fallback;  // a dead planner hands control to the fallback
      if (trace) trace->mode(static_cast<int32_t>(k), static_cast<uint8_t>(mode));
    }

    // ---- control -----------------------------------------------------------
    EgoCommand cmd;
    switch (mode) {
      case Mode::Track:
      case Mode::ReuseLast:
        if (have_active) {
          cmd = track_trajectory(ego, *active, t_us - active_t0_us, sc.ego_wheelbase);
        } else {
          cmd = {0.0, 0.0};  // before the first plan: coast at the logged speed
        }
        break;
      case Mode::Hold:
        cmd = last_cmd;
        break;
      case Mode::Fallback:
        cmd = fallback_command(ego, sc.map, sc.ego_wheelbase);
        break;
    }
    last_cmd = cmd;
    const bool stale = mode != Mode::Track || (have_active && t_us - active_t0_us > cfg.plan_period_us + cfg.budget_us);
    metrics.record_stale(stale);

    // ---- world update ------------------------------------------------------
    const Box eb = ego_box(ego, sc.ego_length, sc.ego_width, sc.ego_wheelbase);
    const double ego_v = ego.v;
    model.step(ego, cmd, static_cast<double>(kTickUs) * 1e-6);
    agents.step(k, eb, ego_v);
    clock.advance();

    metrics.observe(k + 1, ego, agents);
    hash_state(fp, k + 1, ego, agents, static_cast<uint8_t>(mode));
    if (trace) {
      trace->ego(static_cast<int32_t>(k + 1), ego);
      if ((k + 1) % kAgentFrameEveryTicks == 0) trace->agents(static_cast<int32_t>(k + 1), agents, ego.x, ego.y);
    }
  }

  if (cfg.loop_probe) cfg.loop_probe(false);
  res.ticks = n_ticks;
  res.metrics = metrics.finish();
  // Fold the latency outcome sequence into the fingerprint: two runs are
  // only identical if they also saw the same deadline outcomes.
  for (int32_t lt : res.latency_ticks) fp.add_i64(lt);
  res.fingerprint = fp.value();
  res.planner_mem_high_water = planner.memory_high_water();
  planner.ipc_round_trips(res.ipc_rtt_ns);
  if (trace) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(res.fingerprint));
    std::string footer = "{\"fingerprint\":\"" + std::string(buf) + "\",\"fault\":\"" + res.fault +
                         "\",\"metrics\":" + res.metrics.to_json() + "}";
    res.trace = trace->finish(footer);
  }
  res.wall_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - wall0).count();
  return res;
}

std::string RunResult::to_json() const {
  char fpbuf[32];
  std::snprintf(fpbuf, sizeof fpbuf, "%016llx", static_cast<unsigned long long>(fingerprint));
  std::string s = "{\"scenario_id\":\"" + escape(scenario_id) + "\",\"planner\":\"" + escape(planner) +
                  "\",\"fingerprint\":\"" + fpbuf + "\",\"ticks\":" + std::to_string(ticks) + ",\"fault\":\"" +
                  fault + "\",\"planner_mem_high_water\":" + std::to_string(planner_mem_high_water) +
                  ",\"wall_seconds\":" + std::to_string(wall_seconds) + ",\"metrics\":" + metrics.to_json() +
                  ",\"latency_ticks\":[";
  for (size_t i = 0; i < latency_ticks.size(); ++i) {
    if (i) s += ',';
    s += std::to_string(latency_ticks[i]);
  }
  s += "]";
  if (!ipc_rtt_ns.empty()) {
    s += ",\"ipc_rtt_us\":[";
    char b[32];
    for (size_t i = 0; i < ipc_rtt_ns.size(); ++i) {
      std::snprintf(b, sizeof b, "%s%.1f", i ? "," : "", static_cast<double>(ipc_rtt_ns[i]) / 1000.0);
      s += b;
    }
    s += "]";
  }
  s += "}";
  return s;
}

}  // namespace crucible
