// Package telemetry wires OpenTelemetry tracing (run -> task spans) and the
// Prometheus metrics exported by the orchestrator, workers and API.
package telemetry

import (
	"context"
	"net/http"
	"os"

	"github.com/prometheus/client_golang/prometheus"
	"github.com/prometheus/client_golang/prometheus/promauto"
	"github.com/prometheus/client_golang/prometheus/promhttp"
	"go.opentelemetry.io/otel"
	"go.opentelemetry.io/otel/attribute"
	"go.opentelemetry.io/otel/exporters/otlp/otlptrace/otlptracehttp"
	"go.opentelemetry.io/otel/propagation"
	"go.opentelemetry.io/otel/sdk/resource"
	sdktrace "go.opentelemetry.io/otel/sdk/trace"
	"go.opentelemetry.io/otel/trace"

	"github.com/aaryanved/crucible/orchestrator/pkg/engine"
)

var (
	QueueDepth = promauto.NewGauge(prometheus.GaugeOpts{
		Name: "crucible_queue_depth", Help: "Tasks waiting in the work queue."})
	QueueInFlight = promauto.NewGauge(prometheus.GaugeOpts{
		Name: "crucible_queue_in_flight", Help: "Tasks leased to workers and not yet acknowledged."})
	TaskDuration = promauto.NewHistogram(prometheus.HistogramOpts{
		Name: "crucible_task_duration_seconds", Help: "Wall time per scenario task on a worker.",
		Buckets: prometheus.ExponentialBuckets(0.005, 2, 14)})
	TasksDone = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "crucible_tasks_total", Help: "Tasks finished by outcome."}, []string{"outcome"})
	DeadlineMissRate = promauto.NewHistogram(prometheus.HistogramOpts{
		Name: "crucible_deadline_miss_rate", Help: "Per-scenario planner deadline miss rate.",
		Buckets: []float64{0, 0.001, 0.01, 0.05, 0.1, 0.25, 0.5, 1}})
	IPCLatency = promauto.NewHistogram(prometheus.HistogramOpts{
		Name: "crucible_ipc_round_trip_seconds", Help: "Engine-planner IPC overhead (round trip minus planner compute) per on-time call.",
		Buckets: prometheus.ExponentialBuckets(1e-6, 2, 20)})
	PlannerFaults = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "crucible_planner_faults_total", Help: "Planner faults by kind."}, []string{"kind"})
	CacheLookups = promauto.NewCounter(prometheus.CounterOpts{
		Name: "crucible_cache_lookups_total", Help: "Result cache lookups."})
	CacheHits = promauto.NewCounter(prometheus.CounterOpts{
		Name: "crucible_cache_hits_total", Help: "Result cache hits."})
	DeterminismMismatch = promauto.NewCounter(prometheus.CounterOpts{
		Name: "crucible_determinism_mismatch_total", Help: "Retried tasks whose fingerprint differed."})
	PackHashMismatch = promauto.NewCounter(prometheus.CounterOpts{
		Name: "crucible_pack_hash_mismatch_total", Help: "Scenario pack downloads failing hash verification."})
	TracesSpooled = promauto.NewCounter(prometheus.CounterOpts{
		Name: "crucible_traces_spooled_total", Help: "Trace uploads buffered locally after object store errors."})
	ResultsSpooled = promauto.NewCounter(prometheus.CounterOpts{
		Name: "crucible_results_spooled_total", Help: "Results buffered to disk while Postgres was unavailable."})
)

// ObserveRun records per-scenario engine outputs.
func ObserveRun(m engine.Metrics, fault string) {
	DeadlineMissRate.Observe(m.DeadlineMissRate)
	if fault != "" {
		PlannerFaults.WithLabelValues(fault).Inc()
	}
}

func Tracer() trace.Tracer { return otel.Tracer("crucible") }

func RunAttrs(runID, suite, planner string, n int) trace.SpanStartOption {
	return trace.WithAttributes(attribute.String("run.id", runID), attribute.String("run.suite", suite),
		attribute.String("run.planner", planner), attribute.Int("run.tasks", n))
}

func TaskAttrs(runID, taskID, scenario string, delivery uint64) trace.SpanStartOption {
	return trace.WithAttributes(attribute.String("run.id", runID), attribute.String("task.id", taskID),
		attribute.String("task.scenario", scenario), attribute.Int64("task.delivery", int64(delivery)))
}

// Setup installs an OTLP/HTTP exporter when OTEL_EXPORTER_OTLP_ENDPOINT is
// set; otherwise spans are no-ops. Returns a shutdown function.
func Setup(ctx context.Context, service string) func(context.Context) error {
	otel.SetTextMapPropagator(propagation.TraceContext{})
	if os.Getenv("OTEL_EXPORTER_OTLP_ENDPOINT") == "" {
		return func(context.Context) error { return nil }
	}
	exp, err := otlptracehttp.New(ctx)
	if err != nil {
		return func(context.Context) error { return nil }
	}
	tp := sdktrace.NewTracerProvider(sdktrace.WithBatcher(exp),
		sdktrace.WithResource(resource.NewSchemaless(attribute.String("service.name", service))))
	otel.SetTracerProvider(tp)
	return tp.Shutdown
}

// MetricsHandler serves Prometheus metrics.
func MetricsHandler() http.Handler { return promhttp.Handler() }

// Serve exposes /metrics on addr in the background (no-op for "").
func Serve(addr string) {
	if addr == "" {
		return
	}
	mux := http.NewServeMux()
	mux.Handle("/metrics", MetricsHandler())
	go func() { _ = http.ListenAndServe(addr, mux) }()
}
