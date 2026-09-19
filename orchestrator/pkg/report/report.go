// Package report aggregates per-scenario metrics into suite-level numbers
// and renders them as a terminal table.
package report

import (
	"encoding/json"
	"fmt"
	"io"
	"sort"
	"strings"

	"github.com/aaryanved/crucible/orchestrator/pkg/engine"
)

// Aggregate is the suite-level summary stored with each run. Rates are
// fractions of scenarios; means are over scenarios.
type Aggregate struct {
	N                    int     `json:"n"`
	Faults               int     `json:"faults"`
	CollisionRate        float64 `json:"collision_rate"`
	AtFaultRate          float64 `json:"at_fault_collision_rate"`
	TTCViolationRate     float64 `json:"ttc_violation_rate"`
	MeanMinTTC           float64 `json:"mean_min_ttc_s"`
	DrivableViolRate     float64 `json:"drivable_violation_rate"`
	RedLightRate         float64 `json:"red_light_violation_rate"`
	MeanProgress         float64 `json:"mean_progress_ratio"`
	MeanComfortViol      float64 `json:"mean_comfort_violation"`
	MeanSpeeding         float64 `json:"mean_speeding_fraction"`
	MeanDeadlineMissRate float64 `json:"mean_deadline_miss_rate"`
	MeanStaleFraction    float64 `json:"mean_stale_decision_fraction"`
}

type Row struct {
	ScenarioID string
	Category   string
	Fault      string
	M          engine.Metrics
}

func Summarize(rows []Row) Aggregate {
	var a Aggregate
	for _, r := range rows {
		a.N++
		if r.Fault != "" {
			a.Faults++
		}
		m := r.M
		if m.Collisions > 0 {
			a.CollisionRate++
		}
		if m.AtFaultCollisions > 0 {
			a.AtFaultRate++
		}
		if m.MinTTCS < 1.5 {
			a.TTCViolationRate++
		}
		if m.DrivableViolationFraction > 0 {
			a.DrivableViolRate++
		}
		if m.RedLightViolations > 0 {
			a.RedLightRate++
		}
		a.MeanMinTTC += m.MinTTCS
		a.MeanProgress += m.ProgressRatio
		a.MeanComfortViol += m.ComfortViolationFraction
		a.MeanSpeeding += m.SpeedingFraction
		a.MeanDeadlineMissRate += m.DeadlineMissRate
		a.MeanStaleFraction += m.StaleDecisionFraction
	}
	if a.N > 0 {
		n := float64(a.N)
		a.CollisionRate /= n
		a.AtFaultRate /= n
		a.TTCViolationRate /= n
		a.DrivableViolRate /= n
		a.RedLightRate /= n
		a.MeanMinTTC /= n
		a.MeanProgress /= n
		a.MeanComfortViol /= n
		a.MeanSpeeding /= n
		a.MeanDeadlineMissRate /= n
		a.MeanStaleFraction /= n
	}
	return a
}

func (a Aggregate) JSON() json.RawMessage {
	b, _ := json.Marshal(a)
	return b
}

// PrintTable writes one line per category plus a total line.
func PrintTable(w io.Writer, rows []Row) {
	byCat := map[string][]Row{}
	for _, r := range rows {
		byCat[r.Category] = append(byCat[r.Category], r)
	}
	cats := make([]string, 0, len(byCat))
	for c := range byCat {
		cats = append(cats, c)
	}
	sort.Strings(cats)
	hdr := fmt.Sprintf("%-38s %5s %7s %7s %7s %7s %7s %7s %7s %7s", "category", "n", "coll", "atfault",
		"ttc<1.5", "offroad", "progress", "comfort", "miss", "stale")
	fmt.Fprintln(w, hdr)
	fmt.Fprintln(w, strings.Repeat("-", len(hdr)))
	line := func(name string, a Aggregate) {
		fmt.Fprintf(w, "%-38s %5d %7.3f %7.3f %7.3f %7.3f %7.3f %7.3f %7.3f %7.3f\n", name, a.N, a.CollisionRate,
			a.AtFaultRate, a.TTCViolationRate, a.DrivableViolRate, a.MeanProgress, a.MeanComfortViol,
			a.MeanDeadlineMissRate, a.MeanStaleFraction)
	}
	for _, c := range cats {
		line(c, Summarize(byCat[c]))
	}
	fmt.Fprintln(w, strings.Repeat("-", len(hdr)))
	line("all", Summarize(rows))
}
