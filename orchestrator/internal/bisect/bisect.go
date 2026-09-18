// Package bisect finds the first commit in a range that regresses a planner.
package bisect

import (
	"context"
	"fmt"
)

// Oracle reports whether a commit is regressed relative to the known-good
// baseline. The CLI's oracle builds the engine at that commit and compares
// it with the baseline on the smoke suite.
type Oracle interface {
	Regressed(ctx context.Context, commit string) (bool, error)
}

type Step struct {
	Commit    string
	Regressed bool
}

// Search does a binary search over commits (oldest first; the known-good
// commit is excluded and the last commit is known bad) and returns the
// first bad commit and the steps taken: at most ceil(log2 n) evaluations.
func Search(ctx context.Context, commits []string, o Oracle, log func(Step)) (string, []Step, error) {
	if len(commits) == 0 {
		return "", nil, fmt.Errorf("empty commit range")
	}
	lo, hi := 0, len(commits)-1 // invariant: commits[hi] is bad, everything before lo is good
	var steps []Step
	for lo < hi {
		mid := (lo + hi) / 2
		bad, err := o.Regressed(ctx, commits[mid])
		if err != nil {
			return "", steps, fmt.Errorf("%s: %w", commits[mid], err)
		}
		st := Step{commits[mid], bad}
		steps = append(steps, st)
		if log != nil {
			log(st)
		}
		if bad {
			hi = mid
		} else {
			lo = mid + 1
		}
	}
	return commits[hi], steps, nil
}
