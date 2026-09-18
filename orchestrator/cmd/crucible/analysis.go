package main

import (
	"context"
	"encoding/json"
	"flag"
	"fmt"
	"math/rand/v2"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"time"

	"github.com/aaryanved/crucible/orchestrator/internal/bisect"
	"github.com/aaryanved/crucible/orchestrator/internal/report"
	"github.com/aaryanved/crucible/orchestrator/internal/runner"
	"github.com/aaryanved/crucible/orchestrator/internal/store"
	"github.com/aaryanved/crucible/orchestrator/internal/suite"
)

func pythonBin() string {
	if p := os.Getenv("CRUCIBLE_PYTHON"); p != "" {
		return p
	}
	if abs, err := filepath.Abs(filepath.Join(".venv", "bin", "python")); err == nil {
		if _, err := os.Stat(abs); err == nil {
			return abs
		}
	}
	return "python3"
}

// aggregator runs `python -m crucible_agg ...` from the aggregator directory.
func aggregator(ctx context.Context, args ...string) ([]byte, error) {
	cmd := exec.CommandContext(ctx, pythonBin(), append([]string{"-m", "crucible_agg"}, args...)...)
	cmd.Dir = "aggregator"
	cmd.Env = append(os.Environ(), "PYTHONPATH=.")
	cmd.Stderr = os.Stderr
	return cmd.Output()
}

func comparisonID(a, b string) string { return "cmp-" + a + "-vs-" + b }

// compareRuns writes the report to Postgres and returns its verdict.
func compareRuns(ctx context.Context, a, b string, print bool) (string, error) {
	tmp, err := os.CreateTemp("", "crucible-report-*.json")
	if err != nil {
		return "", err
	}
	tmp.Close()
	defer os.Remove(tmp.Name())
	args := []string{"compare", "--a", a, "--b", b, "--save", comparisonID(a, b), "--json", tmp.Name()}
	if !print {
		args = append(args, "--quiet")
	}
	out, err := aggregator(ctx, args...)
	if err != nil {
		return "", fmt.Errorf("aggregator: %w", err)
	}
	if print {
		os.Stdout.Write(out)
	}
	var rep struct {
		Verdict string `json:"verdict"`
	}
	b2, _ := os.ReadFile(tmp.Name())
	_ = json.Unmarshal(b2, &rep)
	return rep.Verdict, nil
}

func init() {
	register("compare", "compare two runs (or run two planners) with paired statistics", func(ctx context.Context, args []string) error {
		fs := flag.NewFlagSet("compare", flag.ExitOnError)
		var f runFlags
		f.register(fs)
		a := fs.String("a", "", "baseline run id")
		b := fs.String("b", "", "candidate run id")
		pa := fs.String("planner-a", "", "baseline planner (runs the suite)")
		pb := fs.String("planner-b", "", "candidate planner (runs the suite)")
		sequential := fs.Bool("sequential", false, "stop early once the SPRT decides")
		batch := fs.Int("batch", 20, "scenarios per sequential step")
		orderSeed := fs.Uint64("order-seed", 1, "seed for the sequential evaluation order")
		_ = fs.Parse(args)

		if *a != "" && *b != "" {
			_, err := compareRuns(ctx, *a, *b, true)
			return err
		}
		if *pa == "" || *pb == "" {
			return fmt.Errorf("give --a/--b run ids or --planner-a/--planner-b")
		}
		if *sequential {
			return sequentialCompare(ctx, &f, *pa, *pb, *batch, *orderSeed)
		}
		st, err := openStore(ctx)
		if err != nil {
			return err
		}
		defer st.Close()
		ids := [2]string{}
		for i, p := range []string{*pa, *pb} {
			f.planner = p
			opts, err := f.options(ctx, st)
			if err != nil {
				return err
			}
			out, err := runner.Run(ctx, opts)
			if err != nil {
				return err
			}
			ids[i] = out.RunID
			fmt.Fprintf(os.Stderr, "%s: run %s (%.1fs, %d cached)\n", p, out.RunID, out.Wall.Seconds(), out.CacheHits)
		}
		_, err = compareRuns(ctx, ids[0], ids[1], true)
		return err
	})

	register("smoke", "build a smoke suite from reference runs (sensitivity ranking)", func(ctx context.Context, args []string) error {
		fs := flag.NewFlagSet("smoke", flag.ExitOnError)
		runs := fs.String("runs", "", "comma-separated reference run ids on the same suite")
		k := fs.Int("k", 40, "scenarios in the smoke suite")
		from := fs.String("from", "", "source suite directory")
		out := fs.String("out", "", "output suite directory")
		_ = fs.Parse(args)
		abs := func(p string) string { a, _ := filepath.Abs(p); return a }
		o, err := aggregator(ctx, "smoke", "--runs", *runs, "--k", fmt.Sprint(*k), "--from", abs(*from), "--out", abs(*out))
		os.Stdout.Write(o)
		return err
	})

	register("bisect", "find the commit that introduced a regression", func(ctx context.Context, args []string) error {
		fs := flag.NewFlagSet("bisect", flag.ExitOnError)
		var f runFlags
		f.register(fs)
		good := fs.String("good", "", "known good commit")
		bad := fs.String("bad", "HEAD", "known bad commit")
		smoke := fs.String("smoke", "", "smoke suite used at each step")
		work := fs.String("workdir", "data/bisect", "worktrees and builds")
		_ = fs.Parse(args)
		if *good == "" || *smoke == "" {
			return fmt.Errorf("--good and --smoke are required")
		}
		st, err := openStore(ctx)
		if err != nil {
			return err
		}
		defer st.Close()
		revs, err := exec.Command("git", "rev-list", "--reverse", "--ancestry-path", *good+".."+*bad).Output()
		if err != nil {
			return fmt.Errorf("git rev-list: %w", err)
		}
		commits := strings.Fields(string(revs))
		fmt.Fprintf(os.Stderr, "bisecting %d commits with smoke suite %s\n", len(commits), *smoke)
		o := &gitOracle{st: st, f: f, smoke: *smoke, work: *work}
		base, err := o.run(ctx, *good, *smoke)
		if err != nil {
			return err
		}
		o.baseline = base
		first, steps, err := bisect.Search(ctx, commits, o, func(s bisect.Step) {
			v := "good"
			if s.Regressed {
				v = "REGRESSED"
			}
			fmt.Fprintf(os.Stderr, "  %s  %s\n", s.Commit[:12], v)
		})
		if err != nil {
			return err
		}
		fmt.Printf("first regressed commit: %s (%d smoke evaluations)\n", first, len(steps))
		// Confirm on the full suite.
		fmt.Fprintf(os.Stderr, "confirming on full suite %s\n", f.suite)
		ra, err := o.run(ctx, *good, f.suite)
		if err != nil {
			return err
		}
		rb, err := o.run(ctx, first, f.suite)
		if err != nil {
			return err
		}
		verdict, err := compareRuns(ctx, ra, rb, true)
		if err != nil {
			return err
		}
		fmt.Printf("full-suite confirmation: %s\n", verdict)
		return nil
	})
}

type gitOracle struct {
	st       *store.Store
	f        runFlags
	smoke    string
	work     string
	baseline string
}

// build checks out `commit` in a worktree and builds the engine there.
func (g *gitOracle) build(ctx context.Context, commit string) (string, error) {
	dir, _ := filepath.Abs(filepath.Join(g.work, commit[:12]))
	sim := filepath.Join(dir, "build", "bin", "crucible-sim")
	if _, err := os.Stat(sim); err == nil {
		return sim, nil
	}
	if _, err := os.Stat(dir); err != nil {
		if out, err := exec.CommandContext(ctx, "git", "worktree", "add", "--detach", dir, commit).CombinedOutput(); err != nil {
			return "", fmt.Errorf("worktree: %v %s", err, out)
		}
	}
	for _, c := range [][]string{
		{"cmake", "-S", dir, "-B", filepath.Join(dir, "build"), "-DCMAKE_BUILD_TYPE=Release", "-DCRUCIBLE_BUILD_TESTS=OFF", "-DCRUCIBLE_WITH_ONNX=OFF"},
		{"cmake", "--build", filepath.Join(dir, "build"), "-j", "--target", "crucible-sim", "crucible-planner-host"},
	} {
		if out, err := exec.CommandContext(ctx, c[0], c[1:]...).CombinedOutput(); err != nil {
			return "", fmt.Errorf("%s: %v\n%s", strings.Join(c, " "), err, out)
		}
	}
	return sim, nil
}

func (g *gitOracle) run(ctx context.Context, commit, suiteName string) (string, error) {
	sim, err := g.build(ctx, commit)
	if err != nil {
		return "", err
	}
	s, err := suite.Load(suiteName)
	if err != nil {
		return "", err
	}
	opts := runner.Options{Suite: s, Planner: g.f.planner, Config: g.f.config(), Seed: g.f.seed, Workers: g.f.workers,
		Label: "bisect " + commit[:12], Store: g.st, UseCache: true, SimBin: sim}
	out, err := runner.Run(ctx, opts)
	if err != nil {
		return "", err
	}
	return out.RunID, nil
}

func (g *gitOracle) Regressed(ctx context.Context, commit string) (bool, error) {
	id, err := g.run(ctx, commit, g.smoke)
	if err != nil {
		return false, err
	}
	v, err := compareRuns(ctx, g.baseline, id, false)
	return v == "regressed", err
}

// sequentialCompare runs both planners in batches over a shuffled suite and
// stops as soon as the SPRT reaches a decision.
func sequentialCompare(ctx context.Context, f *runFlags, pa, pb string, batch int, orderSeed uint64) error {
	s, err := suite.Load(f.suite)
	if err != nil {
		return err
	}
	order := rand.New(rand.NewPCG(orderSeed, 0x5eed)).Perm(len(s.Scenarios))
	test := report.NewSPRT()
	start := time.Now()
	decision := ""
	used := 0
	for i := 0; i < len(order) && decision == ""; i += batch {
		var ids []string
		for _, k := range order[i:min(i+batch, len(order))] {
			ids = append(ids, s.Scenarios[k].ID)
		}
		sub := s.Subset(ids)
		var res [2]map[string]report.Row
		for j, p := range []string{pa, pb} {
			out, err := runner.Run(ctx, runner.Options{Suite: sub, Planner: p, Config: f.config(), Seed: f.seed, Workers: f.workers})
			if err != nil {
				return err
			}
			res[j] = map[string]report.Row{}
			for _, r := range out.Rows {
				res[j][r.ScenarioID] = r
			}
		}
		for _, k := range order[i:min(i+batch, len(order))] {
			id := s.Scenarios[k].ID
			used++
			score := report.Divergence(res[0][id].M, res[1][id].M)
			if os.Getenv("CRUCIBLE_DEBUG") != "" && (score >= report.SPRTMinScore || score <= -report.SPRTMinScore) {
				fmt.Fprintf(os.Stderr, "  discordant %s %+.2f\n", id, score)
			}
			if decision = test.Add(score); decision != "" {
				break
			}
		}
	}
	if decision == "" {
		decision = "undecided"
	}
	fmt.Printf("SPRT %s after %d of %d scenarios (%d discordant, LLR %.2f) in %.1fs\n", decision, used,
		len(s.Scenarios), test.Discordant, test.LLR, time.Since(start).Seconds())
	return nil
}
