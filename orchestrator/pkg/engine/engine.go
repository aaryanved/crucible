// Package engine drives crucible-sim worker processes over the line-based
// JSON protocol of `crucible-sim serve`.
package engine

import (
	"bufio"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"sync"
)

// Task is one scenario run.
type Task struct {
	TaskID   string `json:"task_id"`
	Pack     string `json:"pack"`
	Planner  string `json:"planner"`
	BudgetUS int64  `json:"budget_us"`
	PeriodUS int64  `json:"period_us"`
	Policy   string `json:"policy"`
	Seed     uint64 `json:"seed"`
	Reactive bool   `json:"reactive"`
	Trace    string `json:"trace,omitempty"`
	MaxTicks int64  `json:"max_ticks,omitempty"`
	Isolate  string `json:"isolation,omitempty"`
}

// Result is what the engine reports for a task.
type Result struct {
	TaskID              string          `json:"task_id"`
	ScenarioID          string          `json:"scenario_id"`
	Category            string          `json:"category"`
	Planner             string          `json:"planner"`
	Fingerprint         string          `json:"fingerprint"`
	Ticks               int64           `json:"ticks"`
	Fault               string          `json:"fault"`
	Error               string          `json:"error,omitempty"`
	TraceBytes          int64           `json:"trace_bytes"`
	WallSeconds         float64         `json:"wall_seconds"`
	PlannerMemHighWater int64           `json:"planner_mem_high_water"`
	Metrics             json.RawMessage `json:"metrics"`
	LatencyTicks        []int32         `json:"latency_ticks"`
	IPCRoundTripUS      []float64       `json:"ipc_rtt_us,omitempty"`
}

// Metrics is the typed view of Result.Metrics.
type Metrics struct {
	Collisions                int     `json:"collisions"`
	AtFaultCollisions         int     `json:"at_fault_collisions"`
	FirstCollisionS           float64 `json:"first_collision_s"`
	MinTTCS                   float64 `json:"min_ttc_s"`
	TTCViolationFraction      float64 `json:"ttc_violation_fraction"`
	DrivableViolationFraction float64 `json:"drivable_violation_fraction"`
	RedLightViolations        int     `json:"red_light_violations"`
	EgoProgressM              float64 `json:"ego_progress_m"`
	ExpertProgressM           float64 `json:"expert_progress_m"`
	ProgressRatio             float64 `json:"progress_ratio"`
	MaxAbsJerk                float64 `json:"max_abs_jerk"`
	MaxAbsLatAccel            float64 `json:"max_abs_lat_accel"`
	MaxAbsYawRate             float64 `json:"max_abs_yaw_rate"`
	ComfortViolationFraction  float64 `json:"comfort_violation_fraction"`
	SpeedingFraction          float64 `json:"speeding_fraction"`
	MaxOverspeed              float64 `json:"max_overspeed"`
	PlanCycles                int     `json:"plan_cycles"`
	DeadlineMisses            int     `json:"deadline_misses"`
	DeadlineMissRate          float64 `json:"deadline_miss_rate"`
	StaleDecisionFraction     float64 `json:"stale_decision_fraction"`
	SimSeconds                float64 `json:"sim_seconds"`
	TTCHist                   []int   `json:"ttc_hist"`
}

func (r *Result) Typed() (Metrics, error) {
	var m Metrics
	err := json.Unmarshal(r.Metrics, &m)
	return m, err
}

// Proc is one long-lived crucible-sim serve process.
type Proc struct {
	mu     sync.Mutex
	cmd    *exec.Cmd
	stdin  io.WriteCloser
	stdout *bufio.Reader
}

func Start(bin string) (*Proc, error) {
	cmd := exec.Command(bin, "serve")
	cmd.Stderr = os.Stderr
	in, err := cmd.StdinPipe()
	if err != nil {
		return nil, err
	}
	out, err := cmd.StdoutPipe()
	if err != nil {
		return nil, err
	}
	if err := cmd.Start(); err != nil {
		return nil, err
	}
	return &Proc{cmd: cmd, stdin: in, stdout: bufio.NewReaderSize(out, 1<<20)}, nil
}

var ErrEngineDied = errors.New("engine process exited")

// Run executes one task. The process is killed if ctx is cancelled mid-task.
func (p *Proc) Run(ctx context.Context, t Task) (Result, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	line, err := json.Marshal(t)
	if err != nil {
		return Result{}, err
	}
	done := make(chan struct{})
	go func() {
		select {
		case <-ctx.Done():
			_ = p.cmd.Process.Kill()
		case <-done:
		}
	}()
	defer close(done)
	if _, err := p.stdin.Write(append(line, '\n')); err != nil {
		return Result{}, fmt.Errorf("%w: %v", ErrEngineDied, err)
	}
	resp, err := p.stdout.ReadBytes('\n')
	if err != nil {
		if ctx.Err() != nil {
			return Result{}, ctx.Err()
		}
		return Result{}, fmt.Errorf("%w: %v", ErrEngineDied, err)
	}
	var r Result
	if err := json.Unmarshal(resp, &r); err != nil {
		return Result{}, fmt.Errorf("bad engine response: %w", err)
	}
	if r.Error != "" {
		return r, fmt.Errorf("engine: %s", r.Error)
	}
	return r, nil
}

func (p *Proc) Close() error {
	_ = p.stdin.Close()
	return p.cmd.Wait()
}

// Pool runs tasks across a fixed number of engine processes.
type Pool struct {
	procs chan *Proc
	bin   string
}

func NewPool(bin string, n int) (*Pool, error) {
	p := &Pool{procs: make(chan *Proc, n), bin: bin}
	for i := 0; i < n; i++ {
		pr, err := Start(bin)
		if err != nil {
			return nil, err
		}
		p.procs <- pr
	}
	return p, nil
}

func (p *Pool) Run(ctx context.Context, t Task) (Result, error) {
	pr := <-p.procs
	r, err := pr.Run(ctx, t)
	if errors.Is(err, ErrEngineDied) || ctx.Err() != nil {
		// Replace a dead process so the pool keeps its size.
		_ = pr.Close()
		if np, serr := Start(p.bin); serr == nil {
			pr = np
		}
	}
	p.procs <- pr
	return r, err
}

func (p *Pool) Close() {
	for i := 0; i < cap(p.procs); i++ {
		pr := <-p.procs
		_ = pr.Close()
	}
}

// FileSHA256 is used for pack hashes and the engine version.
func FileSHA256(path string) (string, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer f.Close()
	h := sha256.New()
	if _, err := io.Copy(h, f); err != nil {
		return "", err
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

// Version identifies the engine build: the hash of the binary itself, so any
// rebuild that could change behaviour invalidates cached results.
func Version(bin string) (string, error) {
	h, err := FileSHA256(bin)
	if err != nil {
		return "", err
	}
	return "sha256:" + h[:16], nil
}
