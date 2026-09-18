// crucible: the command-line front end.
//
//	crucible migrate
//	crucible run --suite NAME --planner SPEC [--budget-ms N] [--policy P] [--workers N]
//	crucible runs
package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"os/signal"
	"runtime"
	"syscall"
	"text/tabwriter"
	"time"

	"github.com/aaryanved/crucible/orchestrator/internal/cache"
	"github.com/aaryanved/crucible/orchestrator/internal/report"
	"github.com/aaryanved/crucible/orchestrator/internal/runner"
	"github.com/aaryanved/crucible/orchestrator/internal/store"
	"github.com/aaryanved/crucible/orchestrator/internal/suite"
)

type command struct {
	name string
	help string
	run  func(ctx context.Context, args []string) error
}

var commands []command

func register(name, help string, run func(ctx context.Context, args []string) error) {
	commands = append(commands, command{name, help, run})
}

func main() {
	ctx, cancel := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer cancel()
	if len(os.Args) < 2 {
		usage()
		os.Exit(2)
	}
	for _, c := range commands {
		if c.name == os.Args[1] {
			if err := c.run(ctx, os.Args[2:]); err != nil {
				fmt.Fprintln(os.Stderr, "error:", err)
				os.Exit(1)
			}
			return
		}
	}
	usage()
	os.Exit(2)
}

func usage() {
	fmt.Fprintln(os.Stderr, "usage: crucible <command> [flags]")
	w := tabwriter.NewWriter(os.Stderr, 0, 4, 2, ' ', 0)
	for _, c := range commands {
		fmt.Fprintf(w, "  %s\t%s\n", c.name, c.help)
	}
	w.Flush()
}

func openStore(ctx context.Context) (*store.Store, error) {
	st, err := store.Open(ctx, store.DSN())
	if err != nil {
		return nil, fmt.Errorf("postgres (%s): %w", store.DSN(), err)
	}
	if err := st.Migrate(ctx); err != nil {
		st.Close()
		return nil, err
	}
	return st, nil
}

// runFlags are shared by run, compare and bisect.
type runFlags struct {
	suite, planner, policy, label, traceDir string
	budgetMS, periodMS                      int64
	seed                                    uint64
	workers                                 int
	noReactive, noDB, noCache               bool
	traceSample                             float64
}

func (f *runFlags) register(fs *flag.FlagSet) {
	fs.StringVar(&f.suite, "suite", "synthetic-200", "suite name or directory")
	fs.StringVar(&f.planner, "planner", "pdm", "planner spec, e.g. pdm or pdm:speeds=3")
	fs.StringVar(&f.policy, "policy", "reuse_last", "deadline-miss policy: reuse_last | hold | fallback_controller")
	fs.StringVar(&f.label, "label", "", "free-form run label")
	fs.StringVar(&f.traceDir, "trace-dir", "data/traces", "directory for kept traces (empty disables)")
	fs.Float64Var(&f.traceSample, "trace-sample", 0.02, "fraction of unflagged scenarios whose trace is kept")
	fs.Int64Var(&f.budgetMS, "budget-ms", 100, "compute budget per planning call")
	fs.Int64Var(&f.periodMS, "period-ms", 100, "planning period")
	fs.Uint64Var(&f.seed, "seed", 0, "run seed")
	fs.IntVar(&f.workers, "workers", runtime.NumCPU(), "local engine processes")
	fs.BoolVar(&f.noReactive, "no-reactive", false, "replay agents instead of simulating them")
	fs.BoolVar(&f.noDB, "no-db", false, "do not persist to Postgres")
	fs.BoolVar(&f.noCache, "no-cache", false, "ignore the result cache")
}

func (f *runFlags) config() cache.Config {
	return cache.Config{BudgetUS: f.budgetMS * 1000, PeriodUS: f.periodMS * 1000, Policy: f.policy,
		Reactive: !f.noReactive, MaxTicks: -1}
}

func (f *runFlags) options(ctx context.Context, st *store.Store) (runner.Options, error) {
	s, err := suite.Load(f.suite)
	if err != nil {
		return runner.Options{}, err
	}
	return runner.Options{Suite: s, Planner: f.planner, Config: f.config(), Seed: f.seed, Workers: f.workers,
		Label: f.label, Store: st, UseCache: !f.noCache, TraceDir: f.traceDir, TraceSample: f.traceSample,
		Progress: os.Stderr}, nil
}

func init() {
	register("migrate", "create or upgrade the Postgres schema", func(ctx context.Context, args []string) error {
		st, err := openStore(ctx)
		if err != nil {
			return err
		}
		st.Close()
		fmt.Println("schema up to date")
		return nil
	})

	register("run", "run a planner over a suite and record the results", func(ctx context.Context, args []string) error {
		fs := flag.NewFlagSet("run", flag.ExitOnError)
		var f runFlags
		f.register(fs)
		distributed := fs.Bool("distributed", false, "fan out through JetStream to `crucible worker` processes")
		natsURL := fs.String("nats", envOr("CRUCIBLE_NATS", "nats://127.0.0.1:4222"), "NATS URL (distributed)")
		objURL := fs.String("objects", envOr("CRUCIBLE_OBJECTS", "file://data/objects"), "object store URL (distributed)")
		spoolDir := fs.String("spool-dir", envOr("CRUCIBLE_RESULT_SPOOL", "data/result-spool"), "results spool for Postgres outages")
		isolation := fs.String("isolation", "", "planner isolation on workers: inproc | process")
		timeout := fs.Duration("timeout", time.Hour, "distributed run time limit")
		_ = fs.Parse(args)
		if *distributed {
			return runDistributed(ctx, &f, *natsURL, *objURL, *spoolDir, *isolation, *timeout)
		}
		var st *store.Store
		if !f.noDB {
			var err error
			if st, err = openStore(ctx); err != nil {
				return err
			}
			defer st.Close()
		}
		opts, err := f.options(ctx, st)
		if err != nil {
			return err
		}
		fmt.Fprintf(os.Stderr, "running %s on %s (%d scenarios, %d workers)\n", f.planner, opts.Suite.Name,
			len(opts.Suite.Scenarios), f.workers)
		out, err := runner.Run(ctx, opts)
		if err != nil {
			return err
		}
		report.PrintTable(os.Stdout, out.Rows)
		fmt.Printf("\nrun %s  %d scenarios  %d cached  %.1fs wall\n", out.RunID, len(out.Rows), out.CacheHits,
			out.Wall.Seconds())
		return nil
	})

	register("runs", "list recent runs", func(ctx context.Context, args []string) error {
		st, err := openStore(ctx)
		if err != nil {
			return err
		}
		defer st.Close()
		runs, err := st.ListRuns(ctx, 30)
		if err != nil {
			return err
		}
		w := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
		fmt.Fprintln(w, "id\tsuite\tplanner\tstatus\ttasks\tdone\tcached\tlabel")
		for _, r := range runs {
			fmt.Fprintf(w, "%s\t%s\t%s\t%s\t%d\t%d\t%d\t%s\n", r.ID, r.Suite, r.Planner, r.Status, r.NTasks, r.NDone,
				r.NCached, r.Label)
		}
		return w.Flush()
	})
}
