package main

import (
	"context"
	"encoding/json"
	"fmt"
	"math"
	"os"

	"github.com/aaryanved/crucible/api/trace"
)

// round3 keeps exported replays small: millimetre precision is plenty for drawing.
func round3(v []float32) []float32 {
	for i, x := range v {
		v[i] = float32(math.Round(float64(x)*1000) / 1000)
	}
	return v
}

func init() {
	register("trace-json", "decode a .crtr.zst trace to replay JSON: trace-json IN OUT", func(ctx context.Context, args []string) error {
		if len(args) != 2 {
			return fmt.Errorf("usage: crucible trace-json IN OUT")
		}
		b, err := os.ReadFile(args[0])
		if err != nil {
			return err
		}
		rep, err := trace.Decode(b)
		if err != nil {
			return err
		}
		round3(rep.Ego)
		for i := range rep.Frames {
			round3(rep.Frames[i].States)
		}
		for i := range rep.Plans {
			round3(rep.Plans[i].Points)
		}
		out, _ := json.Marshal(rep)
		return os.WriteFile(args[1], out, 0o644)
	})
}
