package main

import (
	"context"
	"flag"
	"fmt"
	"log/slog"
	"os"
	"runtime"
	"time"

	"github.com/nats-io/nats.go"
	"github.com/nats-io/nats.go/jetstream"

	"github.com/aaryanved/crucible/orchestrator/internal/dist"
	"github.com/aaryanved/crucible/orchestrator/internal/engine"
	"github.com/aaryanved/crucible/orchestrator/internal/objstore"
	"github.com/aaryanved/crucible/orchestrator/internal/queue"
	"github.com/aaryanved/crucible/orchestrator/internal/report"
	"github.com/aaryanved/crucible/orchestrator/internal/runner"
	"github.com/aaryanved/crucible/orchestrator/internal/suite"
	"github.com/aaryanved/crucible/orchestrator/internal/telemetry"
	"github.com/aaryanved/crucible/orchestrator/internal/worker"
)

func envOr(k, def string) string {
	if v := os.Getenv(k); v != "" {
		return v
	}
	return def
}

func connectJS(url string) (*nats.Conn, jetstream.JetStream, error) {
	nc, err := nats.Connect(url, nats.MaxReconnects(-1), nats.ReconnectWait(500*time.Millisecond))
	if err != nil {
		return nil, nil, fmt.Errorf("nats %s: %w", url, err)
	}
	js, err := jetstream.New(nc)
	if err != nil {
		nc.Close()
		return nil, nil, err
	}
	return nc, js, nil
}

func init() {
	register("worker", "pull scenario tasks from JetStream and run them", func(ctx context.Context, args []string) error {
		fs := flag.NewFlagSet("worker", flag.ExitOnError)
		natsURL := fs.String("nats", envOr("CRUCIBLE_NATS", nats.DefaultURL), "NATS URL")
		objURL := fs.String("objects", envOr("CRUCIBLE_OBJECTS", "file://data/objects"), "object store URL")
		slots := fs.Int("slots", runtime.NumCPU(), "concurrent scenarios (engine processes)")
		cacheDir := fs.String("cache-dir", envOr("CRUCIBLE_PACK_CACHE", "data/pack-cache"), "local pack cache")
		spoolDir := fs.String("spool-dir", envOr("CRUCIBLE_TRACE_SPOOL", "data/trace-spool"), "local trace spool")
		lease := fs.Duration("lease", 30*time.Second, "task lease (JetStream AckWait)")
		id := fs.String("id", "", "worker id (default hostname-pid)")
		metrics := fs.String("metrics-addr", envOr("CRUCIBLE_METRICS_ADDR", ""), "serve /metrics on this address")
		_ = fs.Parse(args)
		telemetry.Serve(*metrics)
		shutdown := telemetry.Setup(ctx, "crucible-worker")
		defer shutdown(context.Background())
		if *id == "" {
			h, _ := os.Hostname()
			*id = fmt.Sprintf("%s-%d", h, os.Getpid())
		}
		nc, js, err := connectJS(*natsURL)
		if err != nil {
			return err
		}
		defer nc.Close()
		cons, err := queue.Setup(ctx, js, *lease)
		if err != nil {
			return err
		}
		objs, err := objstore.Open(*objURL)
		if err != nil {
			return err
		}
		retrying := objstore.WithRetry(objs)
		sp, err := objstore.NewSpool(retrying, *spoolDir)
		if err != nil {
			return err
		}
		pool, err := engine.NewPool(runner.SimBin(), *slots)
		if err != nil {
			return err
		}
		defer pool.Close()
		w := &worker.Worker{ID: *id, JS: js, Consumer: cons, Pool: pool, Slots: *slots, Objects: retrying, Spool: sp,
			CacheDir: *cacheDir, Lease: *lease, Log: slog.Default().With("worker", *id)}
		slog.Info("worker started", "id", *id, "slots", *slots, "nats", *natsURL)
		return w.Run(ctx)
	})
}

// runDistributed is `crucible run --distributed`.
func runDistributed(ctx context.Context, f *runFlags, natsURL, objURL, spoolDir, isolation string, timeout time.Duration) error {
	st, err := openStore(ctx)
	if err != nil {
		return err
	}
	defer st.Close()
	s, err := suite.Load(f.suite)
	if err != nil {
		return err
	}
	nc, js, err := connectJS(natsURL)
	if err != nil {
		return err
	}
	defer nc.Close()
	if _, err := queue.Setup(ctx, js, 30*time.Second); err != nil {
		return err
	}
	objs, err := objstore.Open(objURL)
	if err != nil {
		return err
	}
	ev, err := engine.Version(runner.SimBin())
	if err != nil {
		return err
	}
	shutdown := telemetry.Setup(ctx, "crucible-orchestrator")
	defer shutdown(context.Background())
	fmt.Fprintf(os.Stderr, "distributing %s on %s (%d scenarios)\n", f.planner, s.Name, len(s.Scenarios))
	last := time.Now()
	out, err := dist.Run(ctx, dist.Options{Suite: s, Planner: f.planner, Isolation: isolation, Config: f.config(),
		Seed: f.seed, Label: f.label, EngineVersion: ev, Store: st, JS: js, Objects: objstore.WithRetry(objs),
		UseCache: !f.noCache, TraceSample: f.traceSample, SpoolDir: spoolDir, Timeout: timeout,
		Progress: func(done, total int) {
			if time.Since(last) > 2*time.Second || done == total {
				fmt.Fprintf(os.Stderr, "  %d/%d\n", done, total)
				last = time.Now()
			}
		}})
	if err != nil {
		return err
	}
	report.PrintTable(os.Stdout, out.Rows)
	fmt.Printf("\nrun %s  %d scenarios  %d cached  %d redelivered  %d quarantined  %.1fs wall\n", out.RunID,
		len(out.Rows), out.CacheHits, out.Redelivered, len(out.Quarantined), out.Wall.Seconds())
	return nil
}
