// Package store is the Postgres persistence layer: runs, tasks, results,
// the result cache, alerts and comparison reports.
package store

import (
	"context"
	"embed"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"sort"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed migrations/*.sql
var migrations embed.FS

type Store struct {
	Pool *pgxpool.Pool
}

// DSN returns $CRUCIBLE_DB or a local default.
func DSN() string {
	if d := os.Getenv("CRUCIBLE_DB"); d != "" {
		return d
	}
	return "postgres:///crucible?sslmode=disable"
}

func Open(ctx context.Context, dsn string) (*Store, error) {
	cfg, err := pgxpool.ParseConfig(dsn)
	if err != nil {
		return nil, err
	}
	cfg.MaxConns = 16
	pool, err := pgxpool.NewWithConfig(ctx, cfg)
	if err != nil {
		return nil, err
	}
	pctx, cancel := context.WithTimeout(ctx, 3*time.Second)
	defer cancel()
	if err := pool.Ping(pctx); err != nil {
		pool.Close()
		return nil, err
	}
	return &Store{Pool: pool}, nil
}

func (s *Store) Close() { s.Pool.Close() }

func (s *Store) Migrate(ctx context.Context) error {
	entries, err := migrations.ReadDir("migrations")
	if err != nil {
		return err
	}
	names := make([]string, 0, len(entries))
	for _, e := range entries {
		names = append(names, e.Name())
	}
	sort.Strings(names)
	for _, n := range names {
		sql, err := migrations.ReadFile("migrations/" + n)
		if err != nil {
			return err
		}
		if _, err := s.Pool.Exec(ctx, string(sql)); err != nil {
			return fmt.Errorf("migration %s: %w", n, err)
		}
	}
	return nil
}

type Run struct {
	ID            string          `json:"id"`
	Suite         string          `json:"suite"`
	Planner       string          `json:"planner"`
	PlannerDigest string          `json:"planner_digest"`
	Config        json.RawMessage `json:"config"`
	EngineVersion string          `json:"engine_version"`
	Status        string          `json:"status"`
	Label         string          `json:"label"`
	NTasks        int             `json:"n_tasks"`
	NDone         int             `json:"n_done"`
	NCached       int             `json:"n_cached"`
	NFailed       int             `json:"n_failed"`
	Aggregate     json.RawMessage `json:"aggregate,omitempty"`
	CreatedAt     time.Time       `json:"created_at"`
	FinishedAt    *time.Time      `json:"finished_at,omitempty"`
}

func (s *Store) CreateRun(ctx context.Context, r Run) error {
	_, err := s.Pool.Exec(ctx, `insert into runs (id, suite, planner, planner_digest, config, engine_version, status, label, n_tasks)
		values ($1,$2,$3,$4,$5,$6,$7,$8,$9)`,
		r.ID, r.Suite, r.Planner, r.PlannerDigest, r.Config, r.EngineVersion, r.Status, r.Label, r.NTasks)
	return err
}

func (s *Store) FinishRun(ctx context.Context, id, status string, aggregate json.RawMessage) error {
	_, err := s.Pool.Exec(ctx, `update runs set status=$2, aggregate=$3, finished_at=now(),
		n_done=(select count(*) from results where run_id=$1),
		n_cached=(select count(*) from results where run_id=$1 and cached),
		n_failed=(select count(*) from tasks where run_id=$1 and state in ('failed','quarantined'))
		where id=$1`, id, status, aggregate)
	return err
}

func (s *Store) SetRunStatus(ctx context.Context, id, status string) error {
	_, err := s.Pool.Exec(ctx, `update runs set status=$2 where id=$1`, id, status)
	return err
}

func (s *Store) GetRun(ctx context.Context, id string) (Run, error) {
	var r Run
	err := s.Pool.QueryRow(ctx, `select id, suite, planner, planner_digest, config, engine_version, status, label,
		n_tasks, (select count(*) from results where run_id=runs.id), n_cached, n_failed, aggregate, created_at, finished_at
		from runs where id=$1`, id).Scan(&r.ID, &r.Suite, &r.Planner, &r.PlannerDigest, &r.Config, &r.EngineVersion,
		&r.Status, &r.Label, &r.NTasks, &r.NDone, &r.NCached, &r.NFailed, &r.Aggregate, &r.CreatedAt, &r.FinishedAt)
	return r, err
}

func (s *Store) ListRuns(ctx context.Context, limit int) ([]Run, error) {
	rows, err := s.Pool.Query(ctx, `select id, suite, planner, planner_digest, config, engine_version, status, label,
		n_tasks, n_done, n_cached, n_failed, aggregate, created_at, finished_at from runs order by created_at desc limit $1`, limit)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []Run
	for rows.Next() {
		var r Run
		if err := rows.Scan(&r.ID, &r.Suite, &r.Planner, &r.PlannerDigest, &r.Config, &r.EngineVersion, &r.Status,
			&r.Label, &r.NTasks, &r.NDone, &r.NCached, &r.NFailed, &r.Aggregate, &r.CreatedAt, &r.FinishedAt); err != nil {
			return nil, err
		}
		out = append(out, r)
	}
	return out, rows.Err()
}

type Task struct {
	ID         string
	RunID      string
	ScenarioID string
	PackHash   string
	CacheKey   string
	State      string
}

// InsertTasks bulk-loads tasks with COPY.
func (s *Store) InsertTasks(ctx context.Context, tasks []Task) error {
	rows := make([][]any, len(tasks))
	for i, t := range tasks {
		rows[i] = []any{t.ID, t.RunID, t.ScenarioID, t.PackHash, t.CacheKey, t.State}
	}
	_, err := s.Pool.CopyFrom(ctx, pgx.Identifier{"tasks"},
		[]string{"id", "run_id", "scenario_id", "pack_hash", "cache_key", "state"}, pgx.CopyFromRows(rows))
	return err
}

func (s *Store) SetTaskState(ctx context.Context, id, state string) error {
	_, err := s.Pool.Exec(ctx, `update tasks set state=$2, attempts=attempts+1, updated_at=now() where id=$1`, id, state)
	return err
}

type Result struct {
	TaskID       string          `json:"task_id"`
	RunID        string          `json:"run_id"`
	ScenarioID   string          `json:"scenario_id"`
	Category     string          `json:"category"`
	Metrics      json.RawMessage `json:"metrics"`
	Fingerprint  string          `json:"fingerprint"`
	Fault        string          `json:"fault"`
	TraceKey     string          `json:"trace_key"`
	LatencyTicks json.RawMessage `json:"latency_ticks"`
	WallSeconds  float64         `json:"wall_seconds"`
	Worker       string          `json:"worker"`
	Cached       bool            `json:"cached"`
	CacheKey     string          `json:"-"`
}

// Mismatch is reported when a result arrives for a task that already has a
// stored result with a different fingerprint: a retried task that did not
// reproduce. The stored row is never overwritten.
type Mismatch struct {
	TaskID   string
	Stored   string
	Incoming string
}

// WriteResults inserts results idempotently in one round trip. Existing
// rows win; any fingerprint disagreement is returned (and recorded as an
// alert) instead of silently overwriting.
func (s *Store) WriteResults(ctx context.Context, rs []Result) ([]Mismatch, error) {
	if len(rs) == 0 {
		return nil, nil
	}
	b := &pgx.Batch{}
	for _, r := range rs {
		lt := r.LatencyTicks
		if len(lt) == 0 {
			lt = json.RawMessage("[]")
		}
		b.Queue(`with ins as (
			insert into results (task_id, run_id, scenario_id, category, metrics, fingerprint, fault, trace_key,
			  latency_ticks, wall_seconds, worker, cached)
			values ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12)
			on conflict (task_id) do nothing returning task_id)
			select (select count(*) from ins), coalesce((select fingerprint from results where task_id=$1), '')`,
			r.TaskID, r.RunID, r.ScenarioID, r.Category, r.Metrics, r.Fingerprint, r.Fault, r.TraceKey, lt,
			r.WallSeconds, r.Worker, r.Cached)
		if r.CacheKey != "" && r.Fault == "" {
			b.Queue(`insert into result_cache (cache_key, scenario_id, category, metrics, fingerprint, fault, trace_key, latency_ticks)
				values ($1,$2,$3,$4,$5,$6,$7,$8) on conflict (cache_key) do nothing`,
				r.CacheKey, r.ScenarioID, r.Category, r.Metrics, r.Fingerprint, r.Fault, r.TraceKey, lt)
		}
		b.Queue(`update tasks set state=$2, attempts=attempts+1, updated_at=now() where id=$1`, r.TaskID,
			map[bool]string{true: "cached", false: "done"}[r.Cached])
	}
	br := s.Pool.SendBatch(ctx, b)
	var mism []Mismatch
	for _, r := range rs {
		var inserted int
		var stored string
		if err := br.QueryRow().Scan(&inserted, &stored); err != nil {
			br.Close()
			return nil, err
		}
		if inserted == 0 && stored != "" && stored != r.Fingerprint {
			mism = append(mism, Mismatch{TaskID: r.TaskID, Stored: stored, Incoming: r.Fingerprint})
		}
		if r.CacheKey != "" && r.Fault == "" {
			if _, err := br.Exec(); err != nil {
				br.Close()
				return nil, err
			}
		}
		if _, err := br.Exec(); err != nil {
			br.Close()
			return nil, err
		}
	}
	if err := br.Close(); err != nil {
		return nil, err
	}
	for _, m := range mism {
		detail, _ := json.Marshal(map[string]string{"stored": m.Stored, "incoming": m.Incoming})
		if err := s.Alert(ctx, "determinism_mismatch", runOf(m.TaskID), m.TaskID, detail); err != nil {
			return mism, err
		}
	}
	return mism, nil
}

func runOf(taskID string) string {
	for i := 0; i < len(taskID); i++ {
		if taskID[i] == '/' {
			return taskID[:i]
		}
	}
	return ""
}

func (s *Store) Alert(ctx context.Context, kind, runID, taskID string, detail json.RawMessage) error {
	_, err := s.Pool.Exec(ctx, `insert into alerts (kind, run_id, task_id, detail) values ($1,$2,$3,$4)`,
		kind, runID, taskID, detail)
	return err
}

type Alert struct {
	ID        int64           `json:"id"`
	Kind      string          `json:"kind"`
	RunID     string          `json:"run_id"`
	TaskID    string          `json:"task_id"`
	Detail    json.RawMessage `json:"detail"`
	CreatedAt time.Time       `json:"created_at"`
}

func (s *Store) Alerts(ctx context.Context, kind string) ([]Alert, error) {
	rows, err := s.Pool.Query(ctx, `select id, kind, run_id, task_id, detail, created_at from alerts
		where $1 = '' or kind = $1 order by id`, kind)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []Alert
	for rows.Next() {
		var a Alert
		if err := rows.Scan(&a.ID, &a.Kind, &a.RunID, &a.TaskID, &a.Detail, &a.CreatedAt); err != nil {
			return nil, err
		}
		out = append(out, a)
	}
	return out, rows.Err()
}

// CacheLookup returns cached results for the given keys.
func (s *Store) CacheLookup(ctx context.Context, keys []string) (map[string]Result, error) {
	rows, err := s.Pool.Query(ctx, `select cache_key, scenario_id, category, metrics, fingerprint, fault, trace_key,
		coalesce(latency_ticks, '[]'::jsonb) from result_cache where cache_key = any($1)`, keys)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	out := map[string]Result{}
	for rows.Next() {
		var r Result
		if err := rows.Scan(&r.CacheKey, &r.ScenarioID, &r.Category, &r.Metrics, &r.Fingerprint, &r.Fault,
			&r.TraceKey, &r.LatencyTicks); err != nil {
			return nil, err
		}
		out[r.CacheKey] = r
	}
	return out, rows.Err()
}

func (s *Store) Results(ctx context.Context, runID string) ([]Result, error) {
	rows, err := s.Pool.Query(ctx, `select task_id, run_id, scenario_id, category, metrics, fingerprint, fault,
		trace_key, coalesce(latency_ticks,'[]'::jsonb), wall_seconds, worker, cached
		from results where run_id=$1 order by scenario_id`, runID)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []Result
	for rows.Next() {
		var r Result
		if err := rows.Scan(&r.TaskID, &r.RunID, &r.ScenarioID, &r.Category, &r.Metrics, &r.Fingerprint, &r.Fault,
			&r.TraceKey, &r.LatencyTicks, &r.WallSeconds, &r.Worker, &r.Cached); err != nil {
			return nil, err
		}
		out = append(out, r)
	}
	return out, rows.Err()
}

func (s *Store) Quarantine(ctx context.Context, packHash, scenarioID, reason string) error {
	_, err := s.Pool.Exec(ctx, `insert into quarantine (pack_hash, scenario_id, reason) values ($1,$2,$3)
		on conflict (pack_hash) do nothing`, packHash, scenarioID, reason)
	return err
}

func (s *Store) SaveComparison(ctx context.Context, id, a, b string, report json.RawMessage) error {
	_, err := s.Pool.Exec(ctx, `insert into comparisons (id, run_a, run_b, report) values ($1,$2,$3,$4)
		on conflict (id) do update set report = excluded.report, created_at = now()`, id, a, b, report)
	return err
}

func (s *Store) GetComparison(ctx context.Context, id string) (json.RawMessage, error) {
	var rep json.RawMessage
	err := s.Pool.QueryRow(ctx, `select report from comparisons where id=$1`, id).Scan(&rep)
	if errors.Is(err, pgx.ErrNoRows) {
		return nil, ErrNotFound
	}
	return rep, err
}

// ComparisonRef is what a client needs to offer a choice of comparisons
// without fetching each report: the same fields the static demo's
// reports.json carries.
type ComparisonRef struct {
	ID        string    `json:"id"`
	RunA      string    `json:"run_a"`
	RunB      string    `json:"run_b"`
	CreatedAt time.Time `json:"created_at"`
	Suite     string    `json:"suite,omitempty"`
	PlannerA  string    `json:"planner_a,omitempty"`
	PlannerB  string    `json:"planner_b,omitempty"`
	NPairs    int       `json:"n_pairs"`
	Verdict   string    `json:"verdict,omitempty"`
}

func (s *Store) ListComparisons(ctx context.Context, limit int) ([]ComparisonRef, error) {
	rows, err := s.Pool.Query(ctx, `select id, run_a, run_b, created_at,
		coalesce(report->>'suite', report->'run_a'->>'suite', ''),
		coalesce(report->>'planner_a', report->'run_a'->>'planner', ''),
		coalesce(report->>'planner_b', report->'run_b'->>'planner', ''),
		coalesce((report->>'n_pairs')::int, 0),
		coalesce(report->>'verdict', '')
		from comparisons order by created_at desc limit $1`, limit)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []ComparisonRef
	for rows.Next() {
		var c ComparisonRef
		if err := rows.Scan(&c.ID, &c.RunA, &c.RunB, &c.CreatedAt, &c.Suite, &c.PlannerA, &c.PlannerB, &c.NPairs,
			&c.Verdict); err != nil {
			return nil, err
		}
		out = append(out, c)
	}
	return out, rows.Err()
}

var ErrNotFound = errors.New("not found")
