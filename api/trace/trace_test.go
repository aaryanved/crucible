package trace

import (
	"os"
	"os/exec"
	"path/filepath"
	"testing"
)

func TestDecodeEngineTrace(t *testing.T) {
	sim, _ := filepath.Abs("../../build/bin/crucible-sim")
	if _, err := os.Stat(sim); err != nil {
		t.Skip("engine not built")
	}
	dir := t.TempDir()
	pack := filepath.Join(dir, "s.crsc")
	tr := filepath.Join(dir, "s.crtr.zst")
	if out, err := exec.Command(sim, "gen", "--category", "lead_brake", "--seed", "4", "--out", pack).CombinedOutput(); err != nil {
		t.Fatal(err, string(out))
	}
	if out, err := exec.Command(sim, "run", "--scenario", pack, "--planner", "pdm", "--trace", tr, "--budget-ms", "30").CombinedOutput(); err != nil {
		t.Fatal(err, string(out))
	}
	b, _ := os.ReadFile(tr)
	rep, err := Decode(b)
	if err != nil {
		t.Fatal(err)
	}
	if len(rep.Ticks) != 1500 || len(rep.Ego) != 1500*6 {
		t.Fatalf("ticks %d ego %d", len(rep.Ticks), len(rep.Ego))
	}
	if len(rep.Frames) != 150 || len(rep.Plans) != 150 {
		t.Fatalf("frames %d plans %d", len(rep.Frames), len(rep.Plans))
	}
	if len(rep.Meta) == 0 || len(rep.Footer) == 0 {
		t.Fatal("missing meta/footer")
	}
	if _, err := DecodeRaw([]byte("nope")); err == nil {
		t.Fatal("garbage accepted")
	}
}
