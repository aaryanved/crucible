package cache

import "testing"

func TestKeySensitivity(t *testing.T) {
	base := Config{BudgetUS: 100000, PeriodUS: 100000, Policy: "reuse_last", Reactive: true}
	k := Key("pack", "planner", base, 0, "engine")
	if k != Key("pack", "planner", base, 0, "engine") {
		t.Fatal("key not stable")
	}
	variants := []string{
		Key("pack2", "planner", base, 0, "engine"),
		Key("pack", "planner2", base, 0, "engine"),
		Key("pack", "planner", Config{BudgetUS: 50000, PeriodUS: 100000, Policy: "reuse_last", Reactive: true}, 0, "engine"),
		Key("pack", "planner", Config{BudgetUS: 100000, PeriodUS: 100000, Policy: "hold", Reactive: true}, 0, "engine"),
		Key("pack", "planner", base, 1, "engine"),
		Key("pack", "planner", base, 0, "engine2"),
	}
	seen := map[string]bool{k: true}
	for i, v := range variants {
		if seen[v] {
			t.Fatalf("variant %d collides", i)
		}
		seen[v] = true
	}
	// Field separation: concatenation ambiguity must not collide.
	if Key("ab", "c", base, 0, "e") == Key("a", "bc", base, 0, "e") {
		t.Fatal("ambiguous concatenation")
	}
}
