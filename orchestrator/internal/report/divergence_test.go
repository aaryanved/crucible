package report

import (
	"encoding/json"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"

	"github.com/aaryanved/crucible/orchestrator/internal/engine"
)

// The Go port of the divergence score must agree with the Python original.
func TestDivergenceMatchesPython(t *testing.T) {
	py, _ := filepath.Abs(filepath.Join("..", "..", "..", ".venv", "bin", "python"))
	if _, err := os.Stat(py); err != nil {
		t.Skip("python venv not present")
	}
	a := engine.Metrics{Collisions: 0, MinTTCS: 3.2, ProgressRatio: 0.97, ComfortViolationFraction: 0.05,
		DrivableViolationFraction: 0.01, DeadlineMissRate: 0.02}
	b := engine.Metrics{Collisions: 1, AtFaultCollisions: 1, MinTTCS: 0.4, ProgressRatio: 0.8,
		ComfortViolationFraction: 0.12, SpeedingFraction: 0.03, StaleDecisionFraction: 0.2}
	ja, _ := json.Marshal(a)
	jb, _ := json.Marshal(b)
	cmd := exec.Command(py, "-c", "import json,sys; from crucible_agg.compare import divergence; "+
		"print(divergence(json.loads(sys.argv[1]), json.loads(sys.argv[2]))[0])", string(ja), string(jb))
	cmd.Dir = filepath.Join("..", "..", "..", "aggregator")
	out, err := cmd.Output()
	if err != nil {
		t.Fatal(err)
	}
	want, _ := strconv.ParseFloat(strings.TrimSpace(string(out)), 64)
	if got := Divergence(a, b); abs(got-want) > 1e-9 {
		t.Fatalf("go %v python %v", got, want)
	}
}

func abs(x float64) float64 {
	if x < 0 {
		return -x
	}
	return x
}

func TestSPRT(t *testing.T) {
	s := NewSPRT()
	d := ""
	for i := 0; i < 50 && d == ""; i++ {
		d = s.Add(1)
	}
	if d != "regression" {
		t.Fatal(d)
	}
}
