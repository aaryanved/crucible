// Package worker pulls scenario tasks from JetStream, runs them on local
// engine processes and publishes results.
package worker

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"os"
	"path/filepath"
	"sync"
	"time"

	"github.com/nats-io/nats.go/jetstream"

	"github.com/aaryanved/crucible/orchestrator/pkg/engine"
	"github.com/aaryanved/crucible/orchestrator/pkg/objstore"
	"github.com/aaryanved/crucible/orchestrator/pkg/queue"
	"github.com/aaryanved/crucible/orchestrator/pkg/runner"
	"github.com/aaryanved/crucible/orchestrator/pkg/telemetry"
)

type Worker struct {
	ID        string
	JS        jetstream.JetStream
	Consumer  jetstream.Consumer
	Pool      *engine.Pool
	Slots     int // concurrent tasks (engine processes)
	Objects   objstore.Store
	Spool     *objstore.Spool // trace uploads that failed, retried in the background
	CacheDir  string          // local pack cache, keyed by content hash
	Lease     time.Duration
	Log       *slog.Logger
	packMu    sync.Mutex
	packLocks map[string]*sync.Mutex
}

// Run processes tasks until ctx is cancelled.
func (w *Worker) Run(ctx context.Context) error {
	if w.Slots <= 0 {
		w.Slots = 1
	}
	if w.Log == nil {
		w.Log = slog.Default()
	}
	if err := os.MkdirAll(w.CacheDir, 0o755); err != nil {
		return err
	}
	w.packLocks = map[string]*sync.Mutex{}
	if w.Spool != nil {
		go w.Spool.Run(ctx, 2*time.Second)
	}
	sem := make(chan struct{}, w.Slots)
	var wg sync.WaitGroup
	defer wg.Wait()
	for ctx.Err() == nil {
		// Only fetch when a slot is free so leases are not taken early.
		select {
		case sem <- struct{}{}:
		case <-ctx.Done():
			return nil
		}
		batch, err := w.Consumer.Fetch(1, jetstream.FetchMaxWait(2*time.Second))
		if err != nil {
			<-sem
			if ctx.Err() != nil {
				return nil
			}
			w.Log.Warn("fetch failed", "err", err)
			time.Sleep(500 * time.Millisecond)
			continue
		}
		got := false
		for msg := range batch.Messages() {
			got = true
			wg.Add(1)
			go func(m jetstream.Msg) {
				defer wg.Done()
				defer func() { <-sem }()
				w.handle(ctx, m)
			}(msg)
		}
		if !got {
			<-sem
		}
	}
	return nil
}

func (w *Worker) handle(ctx context.Context, msg jetstream.Msg) {
	var t queue.TaskMsg
	if err := json.Unmarshal(msg.Data(), &t); err != nil {
		w.Log.Error("bad task message", "err", err)
		_ = msg.Term()
		return
	}
	meta, _ := msg.Metadata()
	delivery := uint64(1)
	if meta != nil {
		delivery = meta.NumDelivered
	}
	ctx, span := telemetry.Tracer().Start(ctx, "task", telemetry.TaskAttrs(t.RunID, t.TaskID, t.ScenarioID, delivery))
	defer span.End()
	start := time.Now()

	// Heartbeat: keep the lease alive while the engine works.
	hbCtx, stopHB := context.WithCancel(ctx)
	defer stopHB()
	go func() {
		tick := time.NewTicker(w.Lease / 3)
		defer tick.Stop()
		for {
			select {
			case <-hbCtx.Done():
				return
			case <-tick.C:
				_ = msg.InProgress()
			}
		}
	}()

	res := queue.ResultMsg{TaskID: t.TaskID, RunID: t.RunID, Worker: w.ID, Delivery: delivery, PackHash: t.PackHash,
		CacheKey: t.CacheKey}
	pack, err := w.fetchPack(ctx, t.PackKey, t.PackHash)
	switch {
	case errors.Is(err, errCorruptPack):
		res.Quarantined = true
		res.Error = err.Error()
	case err != nil:
		// Transient (object store down): give the task back.
		w.Log.Warn("pack fetch failed; will be redelivered", "task", t.TaskID, "err", err)
		_ = msg.NakWithDelay(2 * time.Second)
		return
	default:
		w.runTask(ctx, t, pack, &res)
	}
	if err := w.publish(ctx, &res); err != nil {
		w.Log.Warn("result publish failed; will be redelivered", "task", t.TaskID, "err", err)
		_ = msg.Nak()
		return
	}
	if err := msg.DoubleAck(ctx); err != nil {
		w.Log.Warn("ack failed", "task", t.TaskID, "err", err)
	}
	telemetry.TaskDuration.Observe(time.Since(start).Seconds())
	telemetry.TasksDone.WithLabelValues(outcome(&res)).Inc()
}

func outcome(r *queue.ResultMsg) string {
	switch {
	case r.Quarantined:
		return "quarantined"
	case r.Error != "":
		return "error"
	case r.Result.Fault != "":
		return "planner_fault"
	}
	return "ok"
}

func (w *Worker) runTask(ctx context.Context, t queue.TaskMsg, pack string, res *queue.ResultMsg) {
	traceFile := filepath.Join(os.TempDir(), fmt.Sprintf("crucible-%s-%d.crtr.zst", sanitize(t.TaskID), time.Now().UnixNano()))
	defer os.Remove(traceFile)
	et := engine.Task{TaskID: t.TaskID, Pack: pack, Planner: t.Planner, BudgetUS: t.BudgetUS, PeriodUS: t.PeriodUS,
		Policy: t.Policy, Seed: t.Seed, Reactive: t.Reactive, MaxTicks: t.MaxTicks, Trace: traceFile,
		Isolate: t.Isolation}
	r, err := w.Pool.Run(ctx, et)
	if err != nil {
		res.Error = err.Error()
		return
	}
	res.Result = r
	m, _ := r.Typed()
	telemetry.ObserveRun(m, r.Fault)
	for _, us := range r.IPCRoundTripUS {
		telemetry.IPCLatency.Observe(us * 1e-6)
	}
	if !runner.KeepTrace(r.ScenarioID, m, r.Fault, t.TraceSample) {
		return
	}
	data, err := os.ReadFile(traceFile)
	if err != nil {
		return
	}
	key := fmt.Sprintf("traces/%s/%s.crtr.zst", t.RunID, r.ScenarioID)
	if w.Spool != nil {
		spooled, err := w.Spool.Put(ctx, key, data)
		if err != nil {
			w.Log.Error("trace lost", "key", key, "err", err)
			return
		}
		if spooled {
			telemetry.TracesSpooled.Inc()
		}
	} else if err := w.Objects.Put(ctx, key, data); err != nil {
		return
	}
	res.TraceKey = key
}

var errCorruptPack = errors.New("scenario pack hash mismatch after refetch")

// fetchPack returns a local path to the verified pack. A pack whose bytes do
// not match its content hash is refetched once; a second mismatch means the
// stored object itself is corrupt and the task is quarantined.
func (w *Worker) fetchPack(ctx context.Context, key, hash string) (string, error) {
	w.packMu.Lock()
	l, ok := w.packLocks[hash]
	if !ok {
		l = &sync.Mutex{}
		w.packLocks[hash] = l
	}
	w.packMu.Unlock()
	l.Lock()
	defer l.Unlock()

	path := filepath.Join(w.CacheDir, hash+".crsc")
	if b, err := os.ReadFile(path); err == nil && sha(b) == hash {
		return path, nil
	}
	for attempt := 0; attempt < 2; attempt++ {
		data, err := w.Objects.Get(ctx, key)
		if err != nil {
			return "", err
		}
		if sha(data) == hash {
			tmp := path + ".tmp"
			if err := os.WriteFile(tmp, data, 0o644); err != nil {
				return "", err
			}
			return path, os.Rename(tmp, path)
		}
		telemetry.PackHashMismatch.Inc()
		w.Log.Warn("pack hash mismatch", "key", key, "attempt", attempt+1)
	}
	return "", errCorruptPack
}

func (w *Worker) publish(ctx context.Context, res *queue.ResultMsg) error {
	b, err := json.Marshal(res)
	if err != nil {
		return err
	}
	var last error
	delay := 100 * time.Millisecond
	for i := 0; i < 8; i++ {
		pctx, cancel := context.WithTimeout(ctx, 5*time.Second)
		_, last = w.JS.Publish(pctx, queue.ResultPrefix+res.RunID, b)
		cancel()
		if last == nil {
			return nil
		}
		time.Sleep(delay)
		delay *= 2
	}
	return last
}

func sha(b []byte) string {
	h := sha256.Sum256(b)
	return hex.EncodeToString(h[:])
}

func sanitize(s string) string {
	out := []byte(s)
	for i, c := range out {
		if c == '/' {
			out[i] = '_'
		}
	}
	return string(out)
}
