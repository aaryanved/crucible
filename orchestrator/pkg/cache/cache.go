// Package cache computes content-addressed result cache keys.
//
// A scenario result is a pure function of (scenario pack bytes, planner
// build, run configuration, seed, engine build). The key hashes exactly
// those, so a hit can be served without re-running and a change to any of
// them is a miss. See docs/decisions/0007-result-cache-key.md.
package cache

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
)

// Config is the part of a run's configuration that affects results.
// Field order is fixed so the JSON encoding is canonical.
type Config struct {
	BudgetUS int64  `json:"budget_us"`
	PeriodUS int64  `json:"period_us"`
	Policy   string `json:"policy"`
	Reactive bool   `json:"reactive"`
	MaxTicks int64  `json:"max_ticks"`
}

func Key(packHash, plannerDigest string, cfg Config, seed uint64, engineVersion string) string {
	c, _ := json.Marshal(cfg)
	h := sha256.New()
	for _, part := range [][]byte{
		[]byte("crucible-cache-v1"), []byte(packHash), []byte(plannerDigest), c,
		[]byte(jsonUint(seed)), []byte(engineVersion),
	} {
		h.Write(part)
		h.Write([]byte{0})
	}
	return hex.EncodeToString(h.Sum(nil))
}

func jsonUint(v uint64) string {
	b, _ := json.Marshal(v)
	return string(b)
}
