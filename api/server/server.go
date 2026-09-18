// Package server is the Crucible HTTP API: runs, results, comparison
// reports, decoded traces, live run progress over SSE, and Prometheus
// metrics.
package server

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/nats-io/nats.go/jetstream"

	"github.com/aaryanved/crucible/api/trace"
	"github.com/aaryanved/crucible/orchestrator/pkg/objstore"
	"github.com/aaryanved/crucible/orchestrator/pkg/queue"
	"github.com/aaryanved/crucible/orchestrator/pkg/store"
	"github.com/aaryanved/crucible/orchestrator/pkg/telemetry"
)

type Server struct {
	Store    *store.Store
	Objects  objstore.Store // may be nil
	JS       jetstream.JetStream
	TraceDir string // local traces written by `crucible run` (not distributed)
	BenchDir string // bench/out, for the budget sweep curves
	WebDir   string // optional static frontend build
	Log      *slog.Logger

	cacheMu sync.Mutex
	cache   map[string][]byte // decoded trace JSON by key, small LRU-ish cache
	order   []string
}

func (s *Server) Handler() http.Handler {
	if s.Log == nil {
		s.Log = slog.Default()
	}
	s.cache = map[string][]byte{}
	mux := http.NewServeMux()
	mux.HandleFunc("GET /healthz", func(w http.ResponseWriter, r *http.Request) { w.Write([]byte("ok")) })
	mux.Handle("GET /metrics", telemetry.MetricsHandler())
	mux.HandleFunc("GET /api/runs", s.listRuns)
	mux.HandleFunc("GET /api/runs/{id}", s.getRun)
	mux.HandleFunc("GET /api/runs/{id}/results", s.getResults)
	mux.HandleFunc("GET /api/runs/{id}/events", s.runEvents)
	mux.HandleFunc("GET /api/comparisons", s.listComparisons)
	mux.HandleFunc("GET /api/comparisons/{id}", s.getComparison)
	mux.HandleFunc("GET /api/trace", s.getTrace)
	mux.HandleFunc("GET /api/sweep", s.getSweep)
	mux.HandleFunc("GET /api/alerts", s.getAlerts)
	if s.WebDir != "" {
		fs := http.FileServer(http.Dir(s.WebDir))
		mux.HandleFunc("GET /", func(w http.ResponseWriter, r *http.Request) {
			p := filepath.Join(s.WebDir, filepath.Clean(r.URL.Path))
			if _, err := os.Stat(p); err != nil {
				http.ServeFile(w, r, filepath.Join(s.WebDir, "index.html")) // client-side routes
				return
			}
			fs.ServeHTTP(w, r)
		})
	}
	return logRequests(s.Log, cors(mux))
}

// PollQueue keeps the queue depth gauges fresh for Prometheus.
func (s *Server) PollQueue(ctx context.Context, every time.Duration) {
	if s.JS == nil {
		return
	}
	t := time.NewTicker(every)
	defer t.Stop()
	for {
		if depth, inflight, err := queue.Depth(ctx, s.JS); err == nil {
			telemetry.QueueDepth.Set(float64(depth))
			telemetry.QueueInFlight.Set(float64(inflight))
		}
		select {
		case <-ctx.Done():
			return
		case <-t.C:
		}
	}
}

func writeJSON(w http.ResponseWriter, v any) {
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(v)
}

func writeRaw(w http.ResponseWriter, b []byte, maxAge int) {
	w.Header().Set("Content-Type", "application/json")
	if maxAge > 0 {
		w.Header().Set("Cache-Control", fmt.Sprintf("public, max-age=%d", maxAge))
	}
	w.Write(b)
}

func httpError(w http.ResponseWriter, code int, err error) {
	http.Error(w, err.Error(), code)
}

func (s *Server) listRuns(w http.ResponseWriter, r *http.Request) {
	limit, _ := strconv.Atoi(r.URL.Query().Get("limit"))
	if limit <= 0 || limit > 500 {
		limit = 50
	}
	runs, err := s.Store.ListRuns(r.Context(), limit)
	if err != nil {
		httpError(w, 500, err)
		return
	}
	writeJSON(w, runs)
}

func (s *Server) getRun(w http.ResponseWriter, r *http.Request) {
	run, err := s.Store.GetRun(r.Context(), r.PathValue("id"))
	if err != nil {
		httpError(w, 404, err)
		return
	}
	writeJSON(w, run)
}

func (s *Server) getResults(w http.ResponseWriter, r *http.Request) {
	res, err := s.Store.Results(r.Context(), r.PathValue("id"))
	if err != nil {
		httpError(w, 500, err)
		return
	}
	writeJSON(w, res)
}

// runEvents streams run progress as server-sent events until the run ends.
func (s *Server) runEvents(w http.ResponseWriter, r *http.Request) {
	fl, ok := w.(http.Flusher)
	if !ok {
		httpError(w, 500, errors.New("streaming unsupported"))
		return
	}
	w.Header().Set("Content-Type", "text/event-stream")
	w.Header().Set("Cache-Control", "no-cache")
	w.Header().Set("X-Accel-Buffering", "no")
	id := r.PathValue("id")
	last := -1
	tick := time.NewTicker(500 * time.Millisecond)
	defer tick.Stop()
	for {
		run, err := s.Store.GetRun(r.Context(), id)
		if err != nil {
			fmt.Fprintf(w, "event: error\ndata: %q\n\n", err.Error())
			fl.Flush()
			return
		}
		if run.NDone != last || run.Status != "running" {
			b, _ := json.Marshal(map[string]any{"id": run.ID, "status": run.Status, "done": run.NDone,
				"total": run.NTasks, "cached": run.NCached, "failed": run.NFailed})
			fmt.Fprintf(w, "event: progress\ndata: %s\n\n", b)
			fl.Flush()
			last = run.NDone
		}
		if run.Status != "running" && run.Status != "pending" {
			fmt.Fprint(w, "event: done\ndata: {}\n\n")
			fl.Flush()
			return
		}
		select {
		case <-r.Context().Done():
			return
		case <-tick.C:
		}
	}
}

func (s *Server) listComparisons(w http.ResponseWriter, r *http.Request) {
	c, err := s.Store.ListComparisons(r.Context(), 50)
	if err != nil {
		httpError(w, 500, err)
		return
	}
	writeJSON(w, c)
}

func (s *Server) getComparison(w http.ResponseWriter, r *http.Request) {
	rep, err := s.Store.GetComparison(r.Context(), r.PathValue("id"))
	if errors.Is(err, store.ErrNotFound) {
		httpError(w, 404, err)
		return
	}
	if err != nil {
		httpError(w, 500, err)
		return
	}
	writeRaw(w, rep, 60)
}

// getTrace serves a decoded trace. Keys under traces/ come from the object
// store (distributed runs); others must be files inside TraceDir.
func (s *Server) getTrace(w http.ResponseWriter, r *http.Request) {
	key := r.URL.Query().Get("key")
	if key == "" {
		httpError(w, 400, errors.New("key required"))
		return
	}
	s.cacheMu.Lock()
	if b, ok := s.cache[key]; ok {
		s.cacheMu.Unlock()
		writeRaw(w, b, 3600)
		return
	}
	s.cacheMu.Unlock()
	var data []byte
	var err error
	switch {
	case strings.HasPrefix(key, "traces/") && s.Objects != nil:
		data, err = s.Objects.Get(r.Context(), key)
	default:
		data, err = s.readLocalTrace(key)
	}
	if err != nil {
		httpError(w, 404, err)
		return
	}
	rep, err := trace.Decode(data)
	if err != nil {
		httpError(w, 422, err)
		return
	}
	b, _ := json.Marshal(rep)
	s.cacheMu.Lock()
	s.cache[key] = b
	s.order = append(s.order, key)
	if len(s.order) > 64 {
		delete(s.cache, s.order[0])
		s.order = s.order[1:]
	}
	s.cacheMu.Unlock()
	writeRaw(w, b, 3600)
}

func (s *Server) readLocalTrace(key string) ([]byte, error) {
	if s.TraceDir == "" {
		return nil, errors.New("no local trace directory configured")
	}
	root, _ := filepath.Abs(s.TraceDir)
	p, _ := filepath.Abs(filepath.Join(root, filepath.Base(key)))
	if !strings.HasPrefix(p, root+string(filepath.Separator)) {
		return nil, errors.New("invalid trace key")
	}
	return os.ReadFile(p)
}

func (s *Server) getSweep(w http.ResponseWriter, r *http.Request) {
	files, _ := filepath.Glob(filepath.Join(s.BenchDir, "budget_sweep_*.json"))
	out := map[string]json.RawMessage{}
	for _, f := range files {
		b, err := os.ReadFile(f)
		if err == nil {
			out[strings.TrimSuffix(strings.TrimPrefix(filepath.Base(f), "budget_sweep_"), ".json")] = b
		}
	}
	writeJSON(w, out)
}

func (s *Server) getAlerts(w http.ResponseWriter, r *http.Request) {
	a, err := s.Store.Alerts(r.Context(), r.URL.Query().Get("kind"))
	if err != nil {
		httpError(w, 500, err)
		return
	}
	writeJSON(w, a)
}

func cors(h http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Access-Control-Allow-Origin", "*")
		if r.Method == http.MethodOptions {
			w.Header().Set("Access-Control-Allow-Methods", "GET")
			return
		}
		h.ServeHTTP(w, r)
	})
}

func logRequests(log *slog.Logger, h http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		t0 := time.Now()
		h.ServeHTTP(w, r)
		if strings.HasPrefix(r.URL.Path, "/api/") {
			log.Debug("request", "path", r.URL.Path, "ms", time.Since(t0).Milliseconds())
		}
	})
}
