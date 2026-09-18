// Package trace decodes engine traces (engine/include/crucible/trace.hpp)
// into the columnar JSON the replay view consumes.
package trace

import (
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"math"

	"github.com/klauspost/compress/zstd"
)

const (
	magic   = 0x52545243 // "CRTR"
	version = 1
)

// Replay is the decoded trace. Ego samples are every tick (10 ms); agent
// frames every 10 ticks. Arrays are flat for compact JSON and fast canvas
// drawing.
type Replay struct {
	Meta   json.RawMessage `json:"meta"`
	Footer json.RawMessage `json:"footer"`
	// Ego, per tick: x, y, heading, v, a, steer (6 floats per tick).
	Ticks []int32   `json:"ticks"`
	Ego   []float32 `json:"ego"`
	// Agent frames: tick, then per agent id, x, y, heading, v.
	Frames []AgentFrame `json:"frames"`
	Plans  []Plan       `json:"plans"`
	Modes  []ModeChange `json:"modes"`
}

type AgentFrame struct {
	Tick   int32     `json:"t"`
	IDs    []int32   `json:"id"`
	States []float32 `json:"s"` // 4 per agent: x, y, heading, v
}

type Plan struct {
	Issued    int32     `json:"i"`
	Applied   int32     `json:"a"` // -1 = missed
	LatencyNS int64     `json:"l"`
	Outcome   uint8     `json:"o"` // 0 on time, 1 late, 2 skipped (busy), 3 crash, 4 timeout, 5 oom
	Points    []float32 `json:"p"` // x, y pairs
}

type ModeChange struct {
	Tick int32 `json:"t"`
	Mode uint8 `json:"m"` // 0 track, 1 reuse_last, 2 hold, 3 fallback
}

var decoder, _ = zstd.NewReader(nil)

type reader struct {
	b   []byte
	off int
	err error
}

func (r *reader) need(n int) bool {
	if r.err != nil {
		return false
	}
	if r.off+n > len(r.b) {
		r.err = errors.New("truncated trace")
		return false
	}
	return true
}
func (r *reader) u8() uint8 {
	if !r.need(1) {
		return 0
	}
	v := r.b[r.off]
	r.off++
	return v
}
func (r *reader) u16() uint16 {
	if !r.need(2) {
		return 0
	}
	v := binary.LittleEndian.Uint16(r.b[r.off:])
	r.off += 2
	return v
}
func (r *reader) u32() uint32 {
	if !r.need(4) {
		return 0
	}
	v := binary.LittleEndian.Uint32(r.b[r.off:])
	r.off += 4
	return v
}
func (r *reader) i32() int32 { return int32(r.u32()) }
func (r *reader) i64() int64 {
	if !r.need(8) {
		return 0
	}
	v := binary.LittleEndian.Uint64(r.b[r.off:])
	r.off += 8
	return int64(v)
}
func (r *reader) f32() float32 { return math.Float32frombits(r.u32()) }
func (r *reader) bytes(n int) []byte {
	if !r.need(n) {
		return nil
	}
	v := r.b[r.off : r.off+n]
	r.off += n
	return v
}

// Decode parses a zstd-compressed trace.
func Decode(compressed []byte) (*Replay, error) {
	raw, err := decoder.DecodeAll(compressed, nil)
	if err != nil {
		return nil, fmt.Errorf("zstd: %w", err)
	}
	return DecodeRaw(raw)
}

func DecodeRaw(raw []byte) (*Replay, error) {
	r := &reader{b: raw}
	if r.u32() != magic {
		return nil, errors.New("not a crucible trace")
	}
	if v := r.u32(); v != version {
		return nil, fmt.Errorf("unsupported trace version %d", v)
	}
	rep := &Replay{}
	rep.Meta = json.RawMessage(r.bytes(int(r.u32())))
	for r.err == nil && r.off < len(raw) {
		switch kind := r.u8(); kind {
		case 0x01:
			rep.Ticks = append(rep.Ticks, r.i32())
			for i := 0; i < 6; i++ {
				rep.Ego = append(rep.Ego, r.f32())
			}
		case 0x02:
			f := AgentFrame{Tick: r.i32()}
			n := int(r.u16())
			f.IDs = make([]int32, n)
			f.States = make([]float32, 4*n)
			for i := 0; i < n; i++ {
				f.IDs[i] = r.i32()
				for j := 0; j < 4; j++ {
					f.States[4*i+j] = r.f32()
				}
			}
			rep.Frames = append(rep.Frames, f)
		case 0x03:
			p := Plan{Issued: r.i32(), Applied: r.i32(), LatencyNS: r.i64(), Outcome: r.u8()}
			n := int(r.u8())
			p.Points = make([]float32, 2*n)
			for i := range p.Points {
				p.Points[i] = r.f32()
			}
			rep.Plans = append(rep.Plans, p)
		case 0x04:
			rep.Modes = append(rep.Modes, ModeChange{Tick: r.i32(), Mode: r.u8()})
		case 0xFF:
			rep.Footer = json.RawMessage(r.bytes(int(r.u32())))
			return rep, r.err
		default:
			return nil, fmt.Errorf("unknown record 0x%02x at %d", kind, r.off-1)
		}
	}
	if r.err != nil {
		return nil, r.err
	}
	return nil, errors.New("trace has no footer")
}
