// Package runner executes a suite on local engine processes: the path used
// by `crucible run` without --distributed, by bisect and by benchmarks.
package runner

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"hash/fnv"
	"io"
	"os"
	"path/filepath"
	"sync"
	"time"

	"github.com/aaryanved/crucible/orchestrator/internal/cache"
	"github.com/aaryanved/crucible/orchestrator/internal/engine"
	"github.com/aaryanved/crucible/orchestrator/internal/report"
	"github.com/aaryanved/crucible/orchestrator/internal/store"
	"github.com/aaryanved/crucible/orchestrator/internal/suite"
)

type Options struct {
	Suite       *suite.Suite
	Planner     string
	Config      cache.Config
	Seed        uint64
	Workers     int
	Label       string
	SimBin      string
	Store       *store.Store // nil: do not persist
	UseCache    bool
	TraceDir    string  // where kept traces go; "" disables traces
	TraceSample float64 // fraction of unflagged scenarios whose full trace is kept
	Progress    io.Writer
}

type Outcome struct {
	RunID     string
	Rows      []report.Row
	Results   []engine.Result
	Aggregate report.Aggregate
	CacheHits int
	Wall      time.Duration
}

func SimBin() string {
	if b := os.Getenv("CRUCIBLE_SIM"); b != "" {
		return b
	}
	return filepath.Join("build", "engine", "cli", "crucible-sim")
}

func NewRunID() string {
	var b [3]byte
	_, _ = rand.Read(b[:])
	return "r" + time.Now().UTC().Format("20060102-150405") + "-" + hex.EncodeToString(b[:])
}

// PlannerDigest identifies a built-in planner build: planners are compiled
// into the engine, so the engine version pins the code.
func PlannerDigest(planner, engineVersion string) string {
	return "builtin:" + planner + "@" + engineVersion
}

// KeepTrace implements the trace sampling rule: always keep flagged
// scenarios (collision, fault, deadline misses), plus a deterministic
// pseudo-random `sample` fraction of the rest keyed on the scenario id so
// both sides of a comparison keep the same scenarios.
func KeepTrace(scenarioID string, m engine.Metrics, fault string, sample float64) bool {
	if fault != "" || m.Collisions > 0 || m.DeadlineMisses > 0 || m.DrivableViolationFraction > 0 {
		return true
	}
	h := fnv.New32a()
	h.Write([]byte(scenarioID))
	return float64(h.Sum32()%10000) < sample*10000
}

func Run(ctx context.Context, o Options) (*Outcome, error) {
	start := time.Now()
	if o.Workers <= 0 {
		o.Workers = 1
	}
	if o.SimBin == "" {
		o.SimBin = SimBin()
	}
	ev, err := engine.Version(o.SimBin)
	if err != nil {
		return nil, fmt.Errorf("engine binary: %w", err)
	}
	digest := PlannerDigest(o.Planner, ev)
	runID := NewRunID()
	cfgJSON, _ := json.Marshal(struct {
		cache.Config
		Seed uint64 `json:"seed"`
	}{o.Config, o.Seed})

	type item struct {
		sc  suite.Scenario
		key string
		tid string
	}
	items := make([]item, len(o.Suite.Scenarios))
	keys := make([]string, len(items))
	for i, sc := range o.Suite.Scenarios {
		k := cache.Key(sc.Hash, digest, o.Config, o.Seed, ev)
		items[i] = item{sc: sc, key: k, tid: runID + "/" + sc.ID}
		keys[i] = k
	}

	cached := map[string]store.Result{}
	if o.Store != nil {
		if err := o.Store.CreateRun(ctx, store.Run{ID: runID, Suite: o.Suite.Name, Planner: o.Planner,
			PlannerDigest: digest, Config: cfgJSON, EngineVersion: ev, Status: "running", Label: o.Label,
			NTasks: len(items)}); err != nil {
			return nil, err
		}
		tasks := make([]store.Task, len(items))
		for i, it := range items {
			tasks[i] = store.Task{ID: it.tid, RunID: runID, ScenarioID: it.sc.ID, PackHash: it.sc.Hash,
				CacheKey: it.key, State: "queued"}
		}
		if err := o.Store.InsertTasks(ctx, tasks); err != nil {
			return nil, err
		}
		if o.UseCache {
			if cached, err = o.Store.CacheLookup(ctx, keys); err != nil {
				return nil, err
			}
		}
	}

	pool, err := engine.NewPool(o.SimBin, o.Workers)
	if err != nil {
		return nil, err
	}
	defer pool.Close()
	if o.TraceDir != "" {
		if err := os.MkdirAll(o.TraceDir, 0o755); err != nil {
			return nil, err
		}
	}

	out := &Outcome{RunID: runID}
	results := make([]engine.Result, len(items))
	rows := make([]report.Row, len(items))
	var mu sync.Mutex
	var pending []store.Result
	var firstErr error
	flush := func() {
		if o.Store == nil || len(pending) == 0 {
			pending = pending[:0]
			return
		}
		if _, err := o.Store.WriteResults(ctx, pending); err != nil && firstErr == nil {
			firstErr = err
		}
		pending = pending[:0]
	}

	sem := make(chan struct{}, o.Workers)
	var wg sync.WaitGroup
	done := 0
	for i, it := range items {
		if c, ok := cached[it.key]; ok {
			var m engine.Metrics
			_ = json.Unmarshal(c.Metrics, &m)
			var lt []int32
			_ = json.Unmarshal(c.LatencyTicks, &lt)
			results[i] = engine.Result{TaskID: it.tid, ScenarioID: c.ScenarioID, Category: c.Category,
				Fingerprint: c.Fingerprint, Fault: c.Fault, Metrics: c.Metrics, LatencyTicks: lt}
			rows[i] = report.Row{ScenarioID: c.ScenarioID, Category: c.Category, Fault: c.Fault, M: m}
			out.CacheHits++
			pending = append(pending, store.Result{TaskID: it.tid, RunID: runID, ScenarioID: c.ScenarioID,
				Category: c.Category, Metrics: c.Metrics, Fingerprint: c.Fingerprint, Fault: c.Fault,
				TraceKey: c.TraceKey, LatencyTicks: c.LatencyTicks, Worker: "cache", Cached: true})
			done++
			continue
		}
		wg.Add(1)
		sem <- struct{}{}
		go func(i int, it item) {
			defer wg.Done()
			defer func() { <-sem }()
			t := engine.Task{TaskID: it.tid, Pack: it.sc.Path, Planner: o.Planner, BudgetUS: o.Config.BudgetUS,
				PeriodUS: o.Config.PeriodUS, Policy: o.Config.Policy, Seed: o.Seed, Reactive: o.Config.Reactive,
				MaxTicks: o.Config.MaxTicks}
			if o.TraceDir != "" {
				t.Trace = filepath.Join(o.TraceDir, runID+"-"+it.sc.ID+".crtr.zst")
			}
			r, err := pool.Run(ctx, t)
			mu.Lock()
			defer mu.Unlock()
			done++
			if err != nil {
				if firstErr == nil {
					firstErr = fmt.Errorf("%s: %w", it.sc.ID, err)
				}
				return
			}
			m, _ := r.Typed()
			traceKey := ""
			if t.Trace != "" {
				if KeepTrace(r.ScenarioID, m, r.Fault, o.TraceSample) {
					traceKey = t.Trace
				} else {
					_ = os.Remove(t.Trace)
				}
			}
			results[i] = r
			rows[i] = report.Row{ScenarioID: r.ScenarioID, Category: r.Category, Fault: r.Fault, M: m}
			lt, _ := json.Marshal(r.LatencyTicks)
			pending = append(pending, store.Result{TaskID: it.tid, RunID: runID, ScenarioID: r.ScenarioID,
				Category: r.Category, Metrics: r.Metrics, Fingerprint: r.Fingerprint, Fault: r.Fault,
				TraceKey: traceKey, LatencyTicks: lt, WallSeconds: r.WallSeconds, Worker: "local", CacheKey: it.key})
			if len(pending) >= 64 {
				flush()
			}
			if o.Progress != nil && done%50 == 0 {
				fmt.Fprintf(o.Progress, "  %d/%d\n", done, len(items))
			}
		}(i, it)
	}
	wg.Wait()
	mu.Lock()
	flush()
	mu.Unlock()
	if firstErr != nil {
		if o.Store != nil {
			_ = o.Store.FinishRun(ctx, runID, "failed", nil)
		}
		return nil, firstErr
	}
	out.Results = results
	out.Rows = rows
	out.Aggregate = report.Summarize(rows)
	out.Wall = time.Since(start)
	if o.Store != nil {
		if err := o.Store.FinishRun(ctx, runID, "done", out.Aggregate.JSON()); err != nil {
			return nil, err
		}
	}
	return out, nil
}
