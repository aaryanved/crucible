package bisect

import (
	"context"
	"fmt"
	"testing"
)

type fake struct {
	firstBad int
	calls    int
}

func (f *fake) Regressed(_ context.Context, c string) (bool, error) {
	f.calls++
	var i int
	fmt.Sscanf(c, "c%d", &i)
	return i >= f.firstBad, nil
}

func TestSearchFindsFirstBad(t *testing.T) {
	for n := 1; n <= 40; n++ {
		commits := make([]string, n)
		for i := range commits {
			commits[i] = fmt.Sprintf("c%d", i)
		}
		for bad := 0; bad < n; bad++ {
			f := &fake{firstBad: bad}
			got, _, err := Search(context.Background(), commits, f, nil)
			if err != nil || got != commits[bad] {
				t.Fatalf("n=%d bad=%d got %s", n, bad, got)
			}
			max := 0
			for 1<<max < n {
				max++
			}
			if f.calls > max {
				t.Fatalf("n=%d: %d calls > %d", n, f.calls, max)
			}
		}
	}
}
