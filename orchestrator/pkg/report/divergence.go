package report

import "math"

import "github.com/aaryanved/crucible/orchestrator/pkg/engine"

// Divergence mirrors aggregator/crucible_agg/compare.py:divergence: a signed
// per-scenario score, positive when B is worse than A. Weights and scales
// must stay in sync with METRICS there (checked by TestDivergenceMatchesPython).
func Divergence(a, b engine.Metrics) float64 {
	b2f := func(x bool) float64 {
		if x {
			return 1
		}
		return 0
	}
	type term struct {
		da, db, weight, scale float64
		worseHigher           bool
	}
	terms := []term{
		{b2f(a.Collisions > 0), b2f(b.Collisions > 0), 10, 1, true},
		{b2f(a.AtFaultCollisions > 0), b2f(b.AtFaultCollisions > 0), 10, 1, true},
		{b2f(a.MinTTCS < 1.5), b2f(b.MinTTCS < 1.5), 3, 1, true},
		{a.MinTTCS, b.MinTTCS, 1, 4, false},
		{a.DrivableViolationFraction, b.DrivableViolationFraction, 5, 0.2, true},
		{b2f(a.RedLightViolations > 0), b2f(b.RedLightViolations > 0), 5, 1, true},
		{a.ProgressRatio, b.ProgressRatio, 2, 0.2, false},
		{a.ComfortViolationFraction, b.ComfortViolationFraction, 1, 0.1, true},
		{a.SpeedingFraction, b.SpeedingFraction, 1, 0.1, true},
		{a.DeadlineMissRate, b.DeadlineMissRate, 2, 0.1, true},
		{a.StaleDecisionFraction, b.StaleDecisionFraction, 1, 0.1, true},
	}
	s := 0.0
	for _, t := range terms {
		sign := 1.0
		if !t.worseHigher {
			sign = -1
		}
		s += t.weight * sign * (t.db - t.da) / t.scale
	}
	return s
}

// SPRTMinScore: a scenario is discordant only if |divergence| reaches this,
// i.e. a material change (a new TTC violation, a large progress loss, a
// collision), not comfort-level noise. Mirrors compare.py:SPRT_MIN_SCORE.
const SPRTMinScore = 1.0

// SPRT is Wald's sequential test on discordant scenario outcomes (see
// aggregator/crucible_agg/stats.py:sprt_discordant).
type SPRT struct {
	P1, Alpha, Beta float64
	LLR             float64
	N, Discordant   int
}

func NewSPRT() *SPRT { return &SPRT{P1: 0.75, Alpha: 0.05, Beta: 0.2} }

// Add feeds one scenario's divergence score and returns "regression",
// "no_regression" or "" while undecided.
func (s *SPRT) Add(score float64) string {
	s.N++
	switch {
	case score >= SPRTMinScore:
		s.LLR += math.Log(s.P1 / 0.5)
		s.Discordant++
	case score <= -SPRTMinScore:
		s.LLR += math.Log((1 - s.P1) / 0.5)
		s.Discordant++
	}
	if s.LLR >= math.Log((1-s.Beta)/s.Alpha) {
		return "regression"
	}
	if s.LLR <= math.Log(s.Beta/(1-s.Alpha)) {
		return "no_regression"
	}
	return ""
}
