package main

import (
	"context"
	"flag"
	"log/slog"
	"net/http"
	"time"

	"github.com/aaryanved/crucible/api/server"
	"github.com/aaryanved/crucible/orchestrator/pkg/objstore"
	"github.com/aaryanved/crucible/orchestrator/pkg/queue"
)

func init() {
	register("api", "serve the HTTP API (and optionally the web build)", func(ctx context.Context, args []string) error {
		fs := flag.NewFlagSet("api", flag.ExitOnError)
		addr := fs.String("addr", envOr("CRUCIBLE_API_ADDR", ":8080"), "listen address")
		natsURL := fs.String("nats", envOr("CRUCIBLE_NATS", ""), "NATS URL for queue metrics (optional)")
		objURL := fs.String("objects", envOr("CRUCIBLE_OBJECTS", "file://data/objects"), "object store URL")
		traceDir := fs.String("trace-dir", "data/traces", "local trace directory")
		benchDir := fs.String("bench-dir", "bench/out", "benchmark results directory")
		webDir := fs.String("web", "", "serve this static web build at /")
		_ = fs.Parse(args)
		st, err := openStore(ctx)
		if err != nil {
			return err
		}
		defer st.Close()
		objs, err := objstore.Open(*objURL)
		if err != nil {
			return err
		}
		srv := &server.Server{Store: st, Objects: objstore.WithRetry(objs), TraceDir: *traceDir, BenchDir: *benchDir,
			WebDir: *webDir}
		if *natsURL != "" {
			nc, js, err := connectJS(*natsURL)
			if err != nil {
				return err
			}
			defer nc.Close()
			if _, err := queue.Setup(ctx, js, 30*time.Second); err != nil {
				return err
			}
			srv.JS = js
			go srv.PollQueue(ctx, 5*time.Second)
		}
		hs := &http.Server{Addr: *addr, Handler: srv.Handler(), ReadHeaderTimeout: 5 * time.Second}
		go func() {
			<-ctx.Done()
			sctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
			defer cancel()
			_ = hs.Shutdown(sctx)
		}()
		slog.Info("api listening", "addr", *addr)
		if err := hs.ListenAndServe(); err != nil && err != http.ErrServerClosed {
			return err
		}
		return nil
	})
}
