// Package queue defines the JetStream topology and message types shared by
// the orchestrator and workers.
//
// Tasks go to a work-queue stream consumed by one durable pull consumer that
// all workers share. A delivered task is leased to one worker for AckWait;
// workers extend the lease with InProgress heartbeats while the engine runs.
// If a worker dies the lease expires and JetStream redelivers the task to
// another worker. Results go to a separate stream, one subject per run, that
// the orchestrator drains and writes to Postgres.
package queue

import (
	"context"
	"errors"
	"time"

	"github.com/nats-io/nats.go/jetstream"

	"github.com/aaryanved/crucible/orchestrator/internal/engine"
)

const (
	TaskStream    = "CRUCIBLE_TASKS"
	TaskSubject   = "crucible.tasks"
	ResultStream  = "CRUCIBLE_RESULTS"
	ResultPrefix  = "crucible.results."
	WorkerDurable = "workers"
	MaxDeliver    = 6
)

// TaskMsg is everything a worker needs to run one scenario.
type TaskMsg struct {
	TaskID      string  `json:"task_id"`
	RunID       string  `json:"run_id"`
	ScenarioID  string  `json:"scenario_id"`
	PackKey     string  `json:"pack_key"`
	PackHash    string  `json:"pack_hash"`
	CacheKey    string  `json:"cache_key"`
	Planner     string  `json:"planner"`
	Isolation   string  `json:"isolation,omitempty"`
	BudgetUS    int64   `json:"budget_us"`
	PeriodUS    int64   `json:"period_us"`
	Policy      string  `json:"policy"`
	Seed        uint64  `json:"seed"`
	Reactive    bool    `json:"reactive"`
	MaxTicks    int64   `json:"max_ticks"`
	TraceSample float64 `json:"trace_sample"`
}

// ResultMsg is a worker's report for one delivery of a task.
type ResultMsg struct {
	TaskID      string        `json:"task_id"`
	RunID       string        `json:"run_id"`
	Worker      string        `json:"worker"`
	Delivery    uint64        `json:"delivery"`
	Result      engine.Result `json:"result"`
	TraceKey    string        `json:"trace_key,omitempty"`
	Error       string        `json:"error,omitempty"`
	Quarantined bool          `json:"quarantined,omitempty"`
	PackHash    string        `json:"pack_hash"`
	CacheKey    string        `json:"cache_key"`
}

// Setup creates (or updates) both streams and the shared worker consumer.
func Setup(ctx context.Context, js jetstream.JetStream, lease time.Duration) (jetstream.Consumer, error) {
	if _, err := js.CreateOrUpdateStream(ctx, jetstream.StreamConfig{
		Name: TaskStream, Subjects: []string{TaskSubject}, Retention: jetstream.WorkQueuePolicy,
		Storage: jetstream.FileStorage,
	}); err != nil {
		return nil, err
	}
	if _, err := js.CreateOrUpdateStream(ctx, jetstream.StreamConfig{
		Name: ResultStream, Subjects: []string{ResultPrefix + ">"}, Retention: jetstream.LimitsPolicy,
		MaxAge: 7 * 24 * time.Hour, Storage: jetstream.FileStorage,
	}); err != nil {
		return nil, err
	}
	return js.CreateOrUpdateConsumer(ctx, TaskStream, jetstream.ConsumerConfig{
		Durable:       WorkerDurable,
		AckPolicy:     jetstream.AckExplicitPolicy,
		AckWait:       lease,
		MaxDeliver:    MaxDeliver,
		MaxAckPending: 4096,
		// Redelivery after a missed lease is immediate; backoff is for naks.
		BackOff: nil,
	})
}

// ResultsConsumer is the orchestrator's durable consumer for one run.
func ResultsConsumer(ctx context.Context, js jetstream.JetStream, runID string) (jetstream.Consumer, error) {
	return js.CreateOrUpdateConsumer(ctx, ResultStream, jetstream.ConsumerConfig{
		Durable:       "orch-" + runID,
		FilterSubject: ResultPrefix + runID,
		AckPolicy:     jetstream.AckExplicitPolicy,
		AckWait:       30 * time.Second,
		DeliverPolicy: jetstream.DeliverAllPolicy,
		MaxAckPending: 10000,
	})
}

// Depth reports tasks waiting plus tasks leased but unacknowledged.
func Depth(ctx context.Context, js jetstream.JetStream) (pending, inFlight uint64, err error) {
	c, err := js.Consumer(ctx, TaskStream, WorkerDurable)
	if err != nil {
		if errors.Is(err, jetstream.ErrConsumerNotFound) {
			return 0, 0, nil
		}
		return 0, 0, err
	}
	info, err := c.Info(ctx)
	if err != nil {
		return 0, 0, err
	}
	return info.NumPending, uint64(info.NumAckPending), nil
}
