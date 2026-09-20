// crucible-sim: the engine binary.
//
//   crucible-sim gen        --category C --seed S --out FILE
//   crucible-sim gen-suite  --out DIR --count N [--seed-base B] [--categories a,b]
//   crucible-sim run        (--scenario FILE | --suite-dir DIR) --planner SPEC [options]
//   crucible-sim info       --scenario FILE
//   crucible-sim trace-dump --trace FILE
//   crucible-sim serve      worker mode: one JSON task per stdin line, one
//                           JSON result per stdout line (see docs/architecture.md)
//
// run options:
//   --budget-ms N        compute budget per planning call (default 100)
//   --period-ms N        planning period (default 100)
//   --policy P           reuse_last | hold | fallback_controller
//   --seed N             run seed (agent parameter jitter)
//   --no-reactive        replay agents from the log
//   --trace FILE         write a zstd trace (single scenario)
//   --trace-dir DIR      write a trace per scenario
//   --repeat N           run each scenario N times and check fingerprints
//   --json               one JSON object per scenario run on stdout
//   --threads N          parallel scenarios (suite mode)
//   --perturb-latency-ms N, --dropout P, --pos-noise M
//                        falsification perturbations (see SimConfig)
//   --isolation M        inproc (default) | process: planner in its own process
//                        behind the shared-memory ring
//   --cpu-cores F        process isolation: cgroup cpu.max quota in cores
//   --mem-mb N           process isolation: memory limit
//   --hard-kill-ms N     process isolation: kill a planner this long past its deadline
//   --isolation container --image IMG [--seccomp PROFILE.json]
//                        run the planner host in a locked-down container (Linux)
//
//   crucible-sim ipc-bench [--calls N] [--planner SPEC]: engine<->planner round trip
//   crucible-sim features --suite-dir DIR --out FILE [--stride K]
//                        learned-planner training pairs from logged states
//   crucible-sim dagger --suite-dir DIR --policy SPEC --teacher SPEC --beta B --out FILE
//                        closed-loop states visited by the policy, labelled by the teacher
#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "crucible/flat_json.hpp"
#include "crucible/process_endpoint.hpp"
#include "crucible/ego_model.hpp"
#include "crucible/scenario.hpp"
#include "crucible/simulator.hpp"
#include "crucible/trace.hpp"
#include "crucible/util.hpp"
#include "features.hpp"
#include "generator.hpp"
#include "registry.hpp"

namespace fs = std::filesystem;
using namespace crucible;

namespace {

struct Args {
  std::string cmd;
  std::map<std::string, std::string> kv;
  bool has(const std::string& k) const { return kv.count(k) > 0; }
  std::string get(const std::string& k, const std::string& def = "") const {
    auto it = kv.find(k);
    return it == kv.end() ? def : it->second;
  }
  long long num(const std::string& k, long long def) const { return has(k) ? std::stoll(get(k)) : def; }
};

Args parse(int argc, char** argv) {
  Args a;
  if (argc > 1) a.cmd = argv[1];
  for (int i = 2; i < argc; ++i) {
    std::string k = argv[i];
    if (k.rfind("--", 0) != 0) continue;
    k = k.substr(2);
    if (i + 1 < argc && std::strncmp(argv[i + 1], "--", 2) != 0) a.kv[k] = argv[++i];
    else a.kv[k] = "1";
  }
  return a;
}

int usage() {
  std::fprintf(stderr,
               "usage: crucible-sim <gen|gen-suite|run|info|trace-dump> [options]\n"
               "see engine/cli/main.cpp for the full option list\n");
  return 2;
}

std::vector<std::string> split(const std::string& s, char sep) {
  std::vector<std::string> out;
  size_t start = 0;
  while (start <= s.size()) {
    size_t p = s.find(sep, start);
    if (p == std::string::npos) p = s.size();
    if (p > start) out.push_back(s.substr(start, p - start));
    start = p + 1;
  }
  return out;
}

int cmd_gen(const Args& a) {
  std::string id;
  auto bytes = synth::generate(a.get("category"), static_cast<uint64_t>(a.num("seed", 0)), &id);
  const std::string out = a.get("out", id + ".crsc");
  write_file(out, bytes);
  std::printf("%s %zu bytes -> %s\n", id.c_str(), bytes.size(), out.c_str());
  return 0;
}

int cmd_gen_suite(const Args& a) {
  const std::string dir = a.get("out");
  if (dir.empty()) return usage();
  fs::create_directories(dir);
  const long long count = a.num("count", 200);
  const long long base = a.num("seed-base", 1000);
  std::vector<std::string> cats = a.has("categories") ? split(a.get("categories"), ',') : synth::categories();
  std::string manifest;
  for (long long i = 0; i < count; ++i) {
    const std::string& c = cats[static_cast<size_t>(i) % cats.size()];
    const uint64_t seed = static_cast<uint64_t>(base + i);
    std::string id;
    auto bytes = synth::generate(c, seed, &id);
    write_file(dir + "/" + id + ".crsc", bytes);
    manifest += id + ".crsc\n";
  }
  std::vector<uint8_t> m(manifest.begin(), manifest.end());
  write_file(dir + "/manifest.txt", m);
  std::printf("generated %lld scenarios in %s\n", count, dir.c_str());
  return 0;
}

struct EndpointSpec {
  std::string planner = "straight";
  std::string isolation = "inproc";
  SandboxLimits limits;
};

std::unique_ptr<PlannerEndpoint> make_endpoint(const EndpointSpec& e) {
  if (e.isolation == "process" || e.isolation == "container") {
    if (e.isolation == "container" && e.limits.container_image.empty())
      throw std::runtime_error("container isolation needs an image");
    return std::make_unique<ProcessEndpoint>(e.planner, e.limits);
  }
  if (e.isolation != "inproc") throw std::runtime_error("unknown isolation " + e.isolation);
  return std::make_unique<planners::InProcessEndpoint>(e.planner);
}

std::vector<std::string> suite_files(const std::string& dir) {
  std::vector<std::string> files;
  const fs::path manifest = fs::path(dir) / "manifest.txt";
  if (fs::exists(manifest)) {
    auto bytes = read_file(manifest.string());
    for (auto& line : split(std::string(bytes.begin(), bytes.end()), '\n'))
      if (!line.empty()) files.push_back((fs::path(dir) / line).string());
  } else {
    for (auto& e : fs::directory_iterator(dir))
      if (e.path().extension() == ".crsc") files.push_back(e.path().string());
    std::sort(files.begin(), files.end());
  }
  return files;
}

int cmd_run(const Args& a) {
  std::vector<std::string> files;
  if (a.has("scenario")) files.push_back(a.get("scenario"));
  else if (a.has("suite-dir")) files = suite_files(a.get("suite-dir"));
  else return usage();
  EndpointSpec es;
  es.planner = a.get("planner", "straight");
  es.isolation = a.get("isolation", "inproc");
  es.limits.cpu_cores = a.has("cpu-cores") ? std::stod(a.get("cpu-cores")) : 0.0;
  es.limits.memory_bytes = a.num("mem-mb", 0) << 20;
  es.limits.hard_kill_ns = a.num("hard-kill-ms", 1000) * 1'000'000;
  if (es.isolation == "container") {
    es.limits.container_image = a.get("image");
    es.limits.seccomp_profile = a.get("seccomp");
  }

  SimConfig cfg;
  cfg.budget_us = a.num("budget-ms", 100) * 1000;
  cfg.plan_period_us = a.num("period-ms", 100) * 1000;
  cfg.seed = static_cast<uint64_t>(a.num("seed", 0));
  cfg.reactive_agents = !a.has("no-reactive");
  if (a.has("max-ticks")) cfg.max_ticks = a.num("max-ticks", -1);
  cfg.perturb_latency_us = a.num("perturb-latency-ms", 0) * 1000;
  if (a.has("dropout")) cfg.perturb_dropout = std::stod(a.get("dropout"));
  if (a.has("pos-noise")) cfg.perturb_pos_noise = std::stod(a.get("pos-noise"));
  if (a.has("policy") && !parse_miss_policy(a.get("policy"), cfg.miss_policy)) {
    std::fprintf(stderr, "unknown policy %s\n", a.get("policy").c_str());
    return 2;
  }
  const bool json = a.has("json");
  const int repeat = static_cast<int>(a.num("repeat", 1));
  const std::string trace_file = a.get("trace");
  const std::string trace_dir = a.get("trace-dir");
  if (!trace_dir.empty()) fs::create_directories(trace_dir);
  const int threads = static_cast<int>(std::max(1LL, a.num("threads", 1)));

  std::atomic<size_t> next{0};
  std::atomic<int> mismatches{0}, failures{0};
  std::mutex out_mu;
  std::vector<RunResult> results(files.size());

  auto worker = [&]() {
    auto ep_ptr = make_endpoint(es);
    PlannerEndpoint& ep = *ep_ptr;
    for (;;) {
      const size_t i = next.fetch_add(1);
      if (i >= files.size()) break;
      try {
        const Scenario sc = load_scenario(files[i]);
        SimConfig c = cfg;
        c.record_trace = !trace_file.empty() || !trace_dir.empty();
        RunResult first;
        for (int r = 0; r < repeat; ++r) {
          RunResult res = simulate(sc, ep, c);
          if (r == 0) {
            first = std::move(res);
            c.record_trace = false;
          } else if (res.fingerprint != first.fingerprint) {
            mismatches++;
            std::lock_guard<std::mutex> lk(out_mu);
            std::fprintf(stderr, "FINGERPRINT MISMATCH %s run %d: %016llx vs %016llx\n", sc.id.c_str(), r,
                         static_cast<unsigned long long>(res.fingerprint),
                         static_cast<unsigned long long>(first.fingerprint));
          }
        }
        if (!first.trace.empty()) {
          const std::string path = !trace_file.empty() ? trace_file : trace_dir + "/" + sc.id + ".crtr.zst";
          write_file(path, zstd_compress(first.trace));
          first.trace.clear();
        }
        std::lock_guard<std::mutex> lk(out_mu);
        if (json) std::printf("%s\n", first.to_json().c_str());
        results[i] = std::move(first);
      } catch (const std::exception& e) {
        failures++;
        std::lock_guard<std::mutex> lk(out_mu);
        std::fprintf(stderr, "error: %s: %s\n", files[i].c_str(), e.what());
      }
    }
  };
  std::vector<std::thread> pool;
  for (int t = 0; t < threads; ++t) pool.emplace_back(worker);
  for (auto& t : pool) t.join();

  if (!json) {
    std::printf("%-34s %4s %4s %6s %6s %6s %6s %6s %16s\n", "scenario", "col", "afc", "minTTC", "prog", "offrd",
                "cmfrt", "miss", "fingerprint");
    for (auto& r : results) {
      if (r.scenario_id.empty()) continue;
      const Metrics& m = r.metrics;
      std::printf("%-34s %4d %4d %6.2f %6.3f %6.3f %6.3f %6.3f %016llx\n", r.scenario_id.c_str(), m.collisions,
                  m.at_fault_collisions, m.min_ttc_s, m.progress_ratio, m.drivable_violation_fraction,
                  m.comfort_violation_fraction, m.deadline_miss_rate, static_cast<unsigned long long>(r.fingerprint));
    }
  }
  if (repeat > 1)
    std::fprintf(stderr, "determinism: %zu scenarios x %d runs, %d fingerprint mismatches\n", files.size(), repeat,
                 mismatches.load());
  return (mismatches > 0 || failures > 0) ? 1 : 0;
}

int cmd_info(const Args& a) {
  const Scenario sc = load_scenario(a.get("scenario"));
  std::printf("id=%s category=%s source=%s lanes=%zu areas=%zu agents=%zu signals=%zu duration=%.1fs ego_log=%zu\n",
              sc.id.c_str(), sc.category.c_str(), sc.source.c_str(), sc.map.lanes().size(), sc.map.areas().size(),
              sc.agents.size(), sc.signals.size(), static_cast<double>(sc.duration_us) * 1e-6, sc.ego_log.size());
  // How much of the logged human drive the map calls drivable: a check on
  // the map, not on any planner. A low number means the converter is
  // missing ground the car actually used.
  int64_t on = 0;
  for (const EgoState& e : sc.ego_log) {
    const Box b = ego_box(e, sc.ego_length, sc.ego_width, sc.ego_wheelbase);
    double xs[4], ys[4];
    box_corners(b, xs, ys);
    bool all = true;
    for (int i = 0; i < 4; ++i) all = all && sc.map.drivable(xs[i], ys[i]);
    on += all ? 1 : 0;
  }
  std::printf("expert_on_drivable=%.3f\n", static_cast<double>(on) / static_cast<double>(sc.ego_log.size()));
  return 0;
}

int cmd_trace_dump(const Args& a) {
  auto raw = zstd_decompress(read_file(a.get("trace")));
  std::printf("raw_bytes=%zu\n", raw.size());
  if (raw.size() < 12) return 1;
  uint32_t len;
  std::memcpy(&len, raw.data() + 8, 4);
  std::printf("%.*s\n", static_cast<int>(std::min<uint32_t>(len, 400)), reinterpret_cast<const char*>(raw.data() + 12));
  return 0;
}

std::string json_escape(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '"' || c == '\\') o += '\\';
    if (c == '\n') { o += "\\n"; continue; }
    o += c;
  }
  return o;
}

// Worker mode. Task fields: task_id, pack, planner, budget_us, period_us,
// policy, seed, reactive, trace (output path, optional), max_ticks.
int cmd_serve(const Args&) {
  std::map<std::string, std::unique_ptr<PlannerEndpoint>> endpoints;
  std::string line;
  while (std::getline(std::cin, line)) {
    if (line.empty()) continue;
    std::string task_id;
    std::string out;
    try {
      const FlatJson t = FlatJson::parse(line);
      task_id = t.str("task_id");
      const Scenario sc = load_scenario(t.str("pack"));
      SimConfig cfg;
      cfg.budget_us = t.num("budget_us", 100'000);
      cfg.plan_period_us = t.num("period_us", 100'000);
      cfg.seed = static_cast<uint64_t>(t.num("seed", 0));
      cfg.reactive_agents = t.boolean("reactive", true);
      cfg.max_ticks = t.num("max_ticks", -1);
      cfg.perturb_latency_us = t.num("perturb_latency_us", 0);
      if (t.has("dropout")) cfg.perturb_dropout = std::stod(t.str("dropout"));
      if (t.has("pos_noise")) cfg.perturb_pos_noise = std::stod(t.str("pos_noise"));
      if (t.has("policy") && !parse_miss_policy(t.str("policy"), cfg.miss_policy))
        throw std::runtime_error("unknown policy " + t.str("policy"));
      const std::string trace = t.str("trace");
      cfg.record_trace = !trace.empty();
      EndpointSpec es;
      es.planner = t.str("planner", "straight");
      es.isolation = t.str("isolation", "inproc");
      es.limits.cpu_cores = t.has("cpu_millicores") ? static_cast<double>(t.num("cpu_millicores", 0)) / 1000.0 : 0.0;
      es.limits.memory_bytes = t.num("mem_mb", 0) << 20;
      es.limits.hard_kill_ns = t.num("hard_kill_ms", 1000) * 1'000'000;
      if (es.isolation == "container") {
        es.limits.container_image = t.str("image");
        es.limits.seccomp_profile = t.str("seccomp");
      }
      const std::string key = es.planner + "|" + es.isolation + "|" + std::to_string(es.limits.cpu_cores) + "|" +
                              std::to_string(es.limits.memory_bytes) + "|" + std::to_string(es.limits.hard_kill_ns) + "|" + es.limits.container_image;
      auto& ep = endpoints[key];
      if (!ep) ep = make_endpoint(es);
      RunResult r = simulate(sc, *ep, cfg);
      size_t trace_bytes = 0;
      if (cfg.record_trace) {
        auto comp = zstd_compress(r.trace);
        trace_bytes = comp.size();
        write_file(trace, comp);
      }
      out = "{\"task_id\":\"" + json_escape(task_id) + "\",\"category\":\"" + json_escape(sc.category) +
            "\",\"trace_bytes\":" + std::to_string(trace_bytes) + "," + r.to_json().substr(1);
    } catch (const std::exception& e) {
      out = "{\"task_id\":\"" + json_escape(task_id) + "\",\"error\":\"" + json_escape(e.what()) + "\"}";
    }
    std::cout << out << '\n' << std::flush;
  }
  return 0;
}

// Training data for the learned planner: for every K-th logged frame with
// 8 s of future, the features of the logged world and the expert's future
// waypoints in route coordinates (see features.hpp). Output: "CRFT", u32 N, u32 F, u32 T, then X (N*F f32),
// Y (N*T f32) and a u32 scenario index per sample.
int cmd_features(const Args& a) {
  const auto files = suite_files(a.get("suite-dir"));
  const int stride = static_cast<int>(a.num("stride", 2));
  std::vector<float> X, Y;
  std::vector<uint32_t> group;
  std::vector<float> f(learned::kFeatures);
  auto agents = std::make_unique<sdk::AgentObs[]>(sdk::kMaxAgents);
  for (size_t si = 0; si < files.size(); ++si) {
    const Scenario sc = load_scenario(files[si]);
    learned::Featurizer feat(sc);
    const int per = static_cast<int>(learned::kOutDt * 1e6 / static_cast<double>(sc.log_dt_us) + 0.5);
    const int n = static_cast<int>(sc.ego_log.size());
    for (int k = 0; k + per * learned::kOutPts < n; k += stride) {
      const EgoState& e = sc.ego_log[static_cast<size_t>(k)];
      sdk::EgoObs ego{e.x, e.y, e.heading, e.v, e.a, e.steer};
      int m = 0;
      for (const auto& t : sc.agents) {
        if (m == sdk::kMaxAgents) break;
        if (static_cast<size_t>(k) >= t.states.size() || !t.states[static_cast<size_t>(k)].valid) continue;
        const AgentState& st = t.states[static_cast<size_t>(k)];
        agents[m++] = {t.id, static_cast<int32_t>(t.type), st.x, st.y, st.heading, st.vx, st.vy, t.length, t.width};
      }
      // Signals as the planner would have seen them at this frame.
      sdk::SignalObs sigs[sdk::kMaxSignals];
      int ns = 0;
      for (const SignalTrack& st : sc.signals) {
        if (ns == sdk::kMaxSignals) break;
        const uint8_t v = sc.signal_state(st.lane, static_cast<int64_t>(k) * sc.log_dt_us);
        if (v) sigs[ns++] = {st.lane, v, st.stop_s};
      }
      feat.features(ego, agents.get(), m, sigs, ns, f.data());
      X.insert(X.end(), f.begin(), f.end());
      double s0, d0;
      feat.route().project(e.x, e.y, s0, d0);
      for (int j = 1; j <= learned::kOutPts; ++j) {
        const EgoState& fu = sc.ego_log[static_cast<size_t>(k + j * per)];
        double sj, dj;
        feat.route().project(fu.x, fu.y, sj, dj);
        Y.push_back(static_cast<float>((sj - s0) / learned::kPosScale));
        Y.push_back(static_cast<float>(dj / learned::kLatScale));
      }
      group.push_back(static_cast<uint32_t>(si));
    }
  }
  std::vector<uint8_t> out;
  auto put = [&](const void* p, size_t n) { out.insert(out.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); };
  const uint32_t hdr[4] = {0x54465243u, static_cast<uint32_t>(group.size()), learned::kFeatures, 2 * learned::kOutPts};
  put(hdr, sizeof hdr);
  put(X.data(), X.size() * 4);
  put(Y.data(), Y.size() * 4);
  put(group.data(), group.size() * 4);
  write_file(a.get("out"), out);
  std::printf("%zu samples from %zu scenarios -> %s\n", group.size(), files.size(), a.get("out").c_str());
  return 0;
}

// DAgger data collection. Runs the policy in closed loop; at every planning
// call the teacher plans from the same observation and its plan becomes the
// label. With probability beta (seeded per call) the teacher's plan is the
// one executed, so early iterations stay near good states.
class DaggerEndpoint final : public PlannerEndpoint {
 public:
  DaggerEndpoint(const std::string& policy, const std::string& teacher, double beta, std::vector<float>& X,
                 std::vector<float>& Y, std::vector<uint32_t>& G)
      : policy_(planners::make_planner(policy)), teacher_(planners::make_planner(teacher)), beta_(beta),
        X_(X), Y_(Y), G_(G), f_(learned::kFeatures), t_(std::make_unique<sdk::Trajectory>()) {}
  std::string name() const override { return "dagger"; }
  void reset(const sdk::EpisodeContext& ctx) override {
    policy_->reset(ctx);
    teacher_->reset(ctx);
    sc_ = std::make_unique<Scenario>(load_scenario(ctx.pack_path));
    feat_ = std::make_unique<learned::Featurizer>(*sc_);
    ++group_;
  }
  PlanResult plan(const sdk::Observation& obs, sdk::Trajectory& out, int64_t) override {
    teacher_->plan(obs, *t_);
    policy_->plan(obs, out);
    feat_->features(obs.ego, obs.agents, obs.num_agents, obs.signals, obs.num_signals, f_.data());
    double s0, d0;
    feat_->route().project(obs.ego.x, obs.ego.y, s0, d0);
    X_.insert(X_.end(), f_.begin(), f_.end());
    for (int j = 1; j <= learned::kOutPts; ++j) {
      const auto& p = t_->points[std::min(5 * j, t_->num_points - 1)];
      double sj, dj;
      feat_->route().project(p.x, p.y, sj, dj);
      Y_.push_back(static_cast<float>((sj - s0) / learned::kPosScale));
      Y_.push_back(static_cast<float>(dj / learned::kLatScale));
    }
    G_.push_back(group_);
    Rng r(mix_seed(obs.seq, group_));
    if (r.uniform() < beta_) std::memcpy(&out, t_.get(), sizeof(sdk::Trajectory));
    PlanResult res;
    res.outcome = PlanOutcome::OnTime;
    return res;
  }

 private:
  std::unique_ptr<sdk::Planner> policy_, teacher_;
  double beta_;
  std::vector<float>& X_;
  std::vector<float>& Y_;
  std::vector<uint32_t>& G_;
  std::vector<float> f_;
  std::unique_ptr<sdk::Trajectory> t_;
  std::unique_ptr<Scenario> sc_;
  std::unique_ptr<learned::Featurizer> feat_;
  uint32_t group_ = 0;
};

void write_features(const std::string& path, const std::vector<float>& X, const std::vector<float>& Y,
                    const std::vector<uint32_t>& G) {
  std::vector<uint8_t> out;
  auto put = [&](const void* p, size_t n) { out.insert(out.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); };
  const uint32_t hdr[4] = {0x54465243u, static_cast<uint32_t>(G.size()), learned::kFeatures, 2 * learned::kOutPts};
  put(hdr, sizeof hdr);
  put(X.data(), X.size() * 4);
  put(Y.data(), Y.size() * 4);
  put(G.data(), G.size() * 4);
  write_file(path, out);
}

int cmd_dagger(const Args& a) {
  const auto files = suite_files(a.get("suite-dir"));
  std::vector<float> X, Y;
  std::vector<uint32_t> G;
  DaggerEndpoint ep(a.get("policy"), a.get("teacher", "pdm"), a.has("beta") ? std::stod(a.get("beta")) : 0.5, X, Y, G);
  SimConfig cfg;
  for (const auto& f : files) simulate(load_scenario(f), ep, cfg);
  write_features(a.get("out"), X, Y, G);
  std::printf("%zu samples from %zu closed-loop rollouts -> %s\n", G.size(), files.size(), a.get("out").c_str());
  return 0;
}

// Deadline enforcement: planners that answer 1 ms before and 1 ms after a
// budget must be classified on time and late respectively, and a late call
// must be noticed promptly (overshoot = wake-up time minus the deadline).
int cmd_deadline_bench(const Args& a) {
  const int calls = static_cast<int>(a.num("calls", 300));
  const int64_t budget_ms = a.num("budget-ms", 10);
  auto obs = std::make_unique<sdk::Observation>();
  auto traj = std::make_unique<sdk::Trajectory>();
  std::memset(obs.get(), 0, sizeof(sdk::Observation));
  sdk::EpisodeContext ctx{};
  std::string res = "{";
  for (int side = 0; side < 2; ++side) {
    const int64_t sleep_ms = budget_ms + (side ? 1 : -1);
    SandboxLimits lim;
    lim.hard_kill_ns = 5'000'000'000LL;
    ProcessEndpoint ep("sleep:ms=" + std::to_string(sleep_ms), lim);
    ep.reset(ctx);
    int correct = 0;
    for (int i = 0; i < calls; ++i) {
      obs->seq = static_cast<uint64_t>(i + 1);
      const PlanResult r = ep.plan(*obs, *traj, budget_ms * 1'000'000);
      correct += side ? r.outcome == PlanOutcome::Late : r.outcome == PlanOutcome::OnTime;
    }
    res += std::string(side ? "," : "") + "\"" + (side ? "late" : "on_time") + "_classified\":" +
           std::to_string(static_cast<double>(correct) / calls);
    if (side) {
      auto v = ep.stats().deadline_overshoot_ns;
      std::sort(v.begin(), v.end());
      auto pct = [&](double p) { return v.empty() ? 0.0 : static_cast<double>(v[static_cast<size_t>(p * (v.size() - 1))]) / 1e6; };
      char b[256];
      std::snprintf(b, sizeof b, ",\"overshoot_ms_p50\":%.3f,\"overshoot_ms_p99\":%.3f,\"overshoot_ms_max\":%.3f", pct(0.5),
                    pct(0.99), pct(1.0));
      res += b;
    }
  }
  std::printf("%s,\"budget_ms\":%lld,\"calls\":%d}\n", res.c_str(), static_cast<long long>(budget_ms), calls);
  return 0;
}

// Round-trip latency of the shared-memory channel with a trivial planner.
int cmd_ipc_bench(const Args& a) {
  const int calls = static_cast<int>(a.num("calls", 20000));
  ProcessEndpoint ep(a.get("planner", "straight"), SandboxLimits{});
  const std::string pack = a.get("scenario");
  sdk::EpisodeContext ctx{};
  std::snprintf(ctx.pack_path, sizeof ctx.pack_path, "%s", pack.c_str());
  ep.reset(ctx);
  auto obs = std::make_unique<sdk::Observation>();
  auto traj = std::make_unique<sdk::Trajectory>();
  std::memset(obs.get(), 0, sizeof(sdk::Observation));
  obs->ego.v = 10.0;
  obs->num_agents = 32;
  for (int i = 0; i < calls; ++i) {
    obs->seq = static_cast<uint64_t>(i + 1);
    ep.plan(*obs, *traj, 100'000'000);
  }
  auto v = ep.stats().round_trip_ns;
  std::sort(v.begin(), v.end());
  auto pct = [&](double p) { return v.empty() ? 0.0 : static_cast<double>(v[static_cast<size_t>(p * (v.size() - 1))]) / 1000.0; };
  std::printf("{\"calls\":%zu,\"p50_us\":%.1f,\"p90_us\":%.1f,\"p99_us\":%.1f,\"p999_us\":%.1f,\"max_us\":%.1f}\n",
              v.size(), pct(0.5), pct(0.9), pct(0.99), pct(0.999), pct(1.0));
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const Args a = parse(argc, argv);
  try {
    if (a.cmd == "gen") return cmd_gen(a);
    if (a.cmd == "gen-suite") return cmd_gen_suite(a);
    if (a.cmd == "run") return cmd_run(a);
    if (a.cmd == "info") return cmd_info(a);
    if (a.cmd == "trace-dump") return cmd_trace_dump(a);
    if (a.cmd == "serve") return cmd_serve(a);
    if (a.cmd == "ipc-bench") return cmd_ipc_bench(a);
    if (a.cmd == "deadline-bench") return cmd_deadline_bench(a);
    if (a.cmd == "features") return cmd_features(a);
    if (a.cmd == "dagger") return cmd_dagger(a);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
  return usage();
}
