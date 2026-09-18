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
//   --isolation M        inproc (default) | process: planner in its own process
//                        behind the shared-memory ring
//   --cpu-cores F        process isolation: cgroup cpu.max quota in cores
//   --mem-mb N           process isolation: memory limit
//   --hard-kill-ms N     process isolation: kill a planner this long past its deadline
//   --isolation container --image IMG [--seccomp PROFILE.json]
//                        run the planner host in a locked-down container (Linux)
//
//   crucible-sim ipc-bench [--calls N] [--planner SPEC]: engine<->planner round trip
#include <algorithm>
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
#include "crucible/scenario.hpp"
#include "crucible/simulator.hpp"
#include "crucible/trace.hpp"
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
  std::printf("id=%s category=%s source=%s lanes=%zu agents=%zu duration=%.1fs ego_log=%zu\n", sc.id.c_str(),
              sc.category.c_str(), sc.source.c_str(), sc.map.lanes().size(), sc.agents.size(),
              static_cast<double>(sc.duration_us) * 1e-6, sc.ego_log.size());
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
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
  return usage();
}
