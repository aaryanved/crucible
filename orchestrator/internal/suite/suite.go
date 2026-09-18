// Package suite resolves named scenario suites to scenario packs.
package suite

import (
	"bufio"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"

	"github.com/aaryanved/crucible/orchestrator/internal/engine"
)

type Scenario struct {
	ID   string // file stem
	Path string
	Hash string // sha256 of the pack bytes
	Size int64
}

type Suite struct {
	Name      string
	Dir       string
	Scenarios []Scenario
}

// Root is where named suites live: $CRUCIBLE_DATA/suites, default data/suites.
func Root() string {
	if d := os.Getenv("CRUCIBLE_DATA"); d != "" {
		return filepath.Join(d, "suites")
	}
	return filepath.Join("data", "suites")
}

// Load resolves a suite by name (a directory under Root) or by path.
func Load(name string) (*Suite, error) {
	dir := name
	if st, err := os.Stat(dir); err != nil || !st.IsDir() {
		dir = filepath.Join(Root(), name)
	}
	files, err := list(dir)
	if err != nil {
		return nil, fmt.Errorf("suite %q: %w", name, err)
	}
	s := &Suite{Name: filepath.Base(dir), Dir: dir}
	for _, f := range files {
		st, err := os.Stat(f)
		if err != nil {
			return nil, err
		}
		h, err := engine.FileSHA256(f)
		if err != nil {
			return nil, err
		}
		s.Scenarios = append(s.Scenarios, Scenario{
			ID: strings.TrimSuffix(filepath.Base(f), ".crsc"), Path: f, Hash: h, Size: st.Size(),
		})
	}
	if len(s.Scenarios) == 0 {
		return nil, fmt.Errorf("suite %q has no scenarios", name)
	}
	return s, nil
}

func list(dir string) ([]string, error) {
	mf, err := os.Open(filepath.Join(dir, "manifest.txt"))
	if err == nil {
		defer mf.Close()
		var out []string
		sc := bufio.NewScanner(mf)
		for sc.Scan() {
			if l := strings.TrimSpace(sc.Text()); l != "" {
				out = append(out, filepath.Join(dir, l))
			}
		}
		return out, sc.Err()
	}
	out, err := filepath.Glob(filepath.Join(dir, "*.crsc"))
	sort.Strings(out)
	return out, err
}

// Subset keeps only the scenarios whose IDs are listed, preserving order.
func (s *Suite) Subset(ids []string) *Suite {
	want := map[string]bool{}
	for _, id := range ids {
		want[id] = true
	}
	out := &Suite{Name: s.Name, Dir: s.Dir}
	for _, sc := range s.Scenarios {
		if want[sc.ID] {
			out.Scenarios = append(out.Scenarios, sc)
		}
	}
	return out
}
