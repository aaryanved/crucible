// Package objstore abstracts the S3-compatible object store (Cloudflare R2
// in production, MinIO locally) that holds scenario packs and traces.
package objstore

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"io"
	"math/rand/v2"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/minio/minio-go/v7"
	"github.com/minio/minio-go/v7/pkg/credentials"
)

var ErrNotFound = errors.New("object not found")

type Store interface {
	Put(ctx context.Context, key string, data []byte) error
	Get(ctx context.Context, key string) ([]byte, error)
	Exists(ctx context.Context, key string) (bool, error)
}

// Open picks a backend from a URL:
//
//	file:///path/to/dir
//	s3://bucket?endpoint=host:port&secure=false   (credentials from
//	    CRUCIBLE_S3_ACCESS_KEY / CRUCIBLE_S3_SECRET_KEY)
func Open(url string) (Store, error) {
	switch {
	case strings.HasPrefix(url, "file://"):
		return NewFS(strings.TrimPrefix(url, "file://"))
	case strings.HasPrefix(url, "s3://"):
		rest := strings.TrimPrefix(url, "s3://")
		bucket, query, _ := strings.Cut(rest, "?")
		endpoint, secure := "", true
		for _, kv := range strings.Split(query, "&") {
			k, v, _ := strings.Cut(kv, "=")
			switch k {
			case "endpoint":
				endpoint = v
			case "secure":
				secure = v != "false"
			}
		}
		s, err := NewS3(endpoint, bucket, os.Getenv("CRUCIBLE_S3_ACCESS_KEY"), os.Getenv("CRUCIBLE_S3_SECRET_KEY"), secure)
		if err != nil {
			return nil, err
		}
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		return s, s.EnsureBucket(ctx)
	}
	return nil, fmt.Errorf("unsupported object store url %q", url)
}

// FS stores objects as files under a root directory.
type FS struct{ root string }

func NewFS(root string) (*FS, error) {
	if err := os.MkdirAll(root, 0o755); err != nil {
		return nil, err
	}
	return &FS{root: root}, nil
}

func (f *FS) path(key string) string { return filepath.Join(f.root, filepath.FromSlash(key)) }

func (f *FS) Put(_ context.Context, key string, data []byte) error {
	p := f.path(key)
	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		return err
	}
	tmp := fmt.Sprintf("%s.tmp%d", p, rand.Int64())
	if err := os.WriteFile(tmp, data, 0o644); err != nil {
		return err
	}
	return os.Rename(tmp, p)
}

func (f *FS) Get(_ context.Context, key string) ([]byte, error) {
	b, err := os.ReadFile(f.path(key))
	if errors.Is(err, os.ErrNotExist) {
		return nil, ErrNotFound
	}
	return b, err
}

func (f *FS) Exists(_ context.Context, key string) (bool, error) {
	_, err := os.Stat(f.path(key))
	if errors.Is(err, os.ErrNotExist) {
		return false, nil
	}
	return err == nil, err
}

// S3 is any S3-compatible service.
type S3 struct {
	c      *minio.Client
	bucket string
}

func NewS3(endpoint, bucket, access, secret string, secure bool) (*S3, error) {
	c, err := minio.New(endpoint, &minio.Options{Creds: credentials.NewStaticV4(access, secret, ""), Secure: secure,
		Region: "auto"})
	if err != nil {
		return nil, err
	}
	return &S3{c: c, bucket: bucket}, nil
}

func (s *S3) EnsureBucket(ctx context.Context) error {
	ok, err := s.c.BucketExists(ctx, s.bucket)
	if err != nil || ok {
		return err
	}
	return s.c.MakeBucket(ctx, s.bucket, minio.MakeBucketOptions{})
}

func (s *S3) Put(ctx context.Context, key string, data []byte) error {
	_, err := s.c.PutObject(ctx, s.bucket, key, bytes.NewReader(data), int64(len(data)), minio.PutObjectOptions{})
	return err
}

func (s *S3) Get(ctx context.Context, key string) ([]byte, error) {
	o, err := s.c.GetObject(ctx, s.bucket, key, minio.GetObjectOptions{})
	if err != nil {
		return nil, err
	}
	defer o.Close()
	b, err := io.ReadAll(o)
	if err != nil {
		var er minio.ErrorResponse
		if errors.As(err, &er) && er.Code == "NoSuchKey" {
			return nil, ErrNotFound
		}
		return nil, err
	}
	return b, nil
}

func (s *S3) Exists(ctx context.Context, key string) (bool, error) {
	_, err := s.c.StatObject(ctx, s.bucket, key, minio.StatObjectOptions{})
	if err != nil {
		var er minio.ErrorResponse
		if errors.As(err, &er) && er.Code == "NoSuchKey" {
			return false, nil
		}
		return false, err
	}
	return true, nil
}

// Retrying wraps a store with jittered exponential backoff. ErrNotFound is
// not retried.
type Retrying struct {
	Inner    Store
	Attempts int
	Base     time.Duration
	Max      time.Duration
}

func WithRetry(s Store) *Retrying {
	return &Retrying{Inner: s, Attempts: 6, Base: 50 * time.Millisecond, Max: 2 * time.Second}
}

func (r *Retrying) do(ctx context.Context, op func() error) error {
	var err error
	delay := r.Base
	for i := 0; i < r.Attempts; i++ {
		if err = op(); err == nil || errors.Is(err, ErrNotFound) {
			return err
		}
		// Full jitter: sleep uniformly in [0, delay).
		sleep := time.Duration(rand.Int64N(int64(delay)))
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(sleep):
		}
		if delay *= 2; delay > r.Max {
			delay = r.Max
		}
	}
	return err
}

func (r *Retrying) Put(ctx context.Context, key string, data []byte) error {
	return r.do(ctx, func() error { return r.Inner.Put(ctx, key, data) })
}

func (r *Retrying) Get(ctx context.Context, key string) ([]byte, error) {
	var out []byte
	err := r.do(ctx, func() error {
		b, err := r.Inner.Get(ctx, key)
		out = b
		return err
	})
	return out, err
}

func (r *Retrying) Exists(ctx context.Context, key string) (bool, error) {
	var out bool
	err := r.do(ctx, func() error {
		b, err := r.Inner.Exists(ctx, key)
		out = b
		return err
	})
	return out, err
}

// Faulty injects failures for tests: while Down is set every call fails;
// FailNext makes the next n calls fail; CorruptNext flips a byte in the next
// n successful Gets.
type Faulty struct {
	Inner       Store
	Down        atomic.Bool
	failNext    atomic.Int64
	corruptNext atomic.Int64
	Calls       atomic.Int64
}

var ErrInjected = errors.New("injected object store failure")

func (f *Faulty) FailNext(n int64)    { f.failNext.Store(n) }
func (f *Faulty) CorruptNext(n int64) { f.corruptNext.Store(n) }

func (f *Faulty) fail() bool {
	f.Calls.Add(1)
	if f.Down.Load() {
		return true
	}
	return f.failNext.Add(-1) >= 0
}

func (f *Faulty) Put(ctx context.Context, key string, data []byte) error {
	if f.fail() {
		return ErrInjected
	}
	return f.Inner.Put(ctx, key, data)
}

func (f *Faulty) Get(ctx context.Context, key string) ([]byte, error) {
	if f.fail() {
		return nil, ErrInjected
	}
	b, err := f.Inner.Get(ctx, key)
	if err == nil && f.corruptNext.Add(-1) >= 0 && len(b) > 0 {
		c := append([]byte(nil), b...)
		c[len(c)/2] ^= 0xff
		return c, nil
	}
	return b, err
}

func (f *Faulty) Exists(ctx context.Context, key string) (bool, error) {
	if f.fail() {
		return false, ErrInjected
	}
	return f.Inner.Exists(ctx, key)
}

// Spool buffers uploads that failed after retries on local disk and
// re-uploads them in the background until they succeed.
type Spool struct {
	store Store
	dir   string
	mu    sync.Mutex
}

func NewSpool(store Store, dir string) (*Spool, error) {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, err
	}
	return &Spool{store: store, dir: dir}, nil
}

func spoolName(key string) string { return strings.ReplaceAll(key, "/", "__") }

// Put tries the store and falls back to the local spool; it only fails if
// the local disk write fails too.
func (s *Spool) Put(ctx context.Context, key string, data []byte) (spooled bool, err error) {
	if err := s.store.Put(ctx, key, data); err == nil {
		return false, nil
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	return true, os.WriteFile(filepath.Join(s.dir, spoolName(key)), data, 0o644)
}

// Pending lists spooled keys.
func (s *Spool) Pending() []string {
	entries, _ := os.ReadDir(s.dir)
	var keys []string
	for _, e := range entries {
		keys = append(keys, strings.ReplaceAll(e.Name(), "__", "/"))
	}
	return keys
}

// Flush uploads everything spooled; returns how many remain.
func (s *Spool) Flush(ctx context.Context) int {
	s.mu.Lock()
	defer s.mu.Unlock()
	entries, _ := os.ReadDir(s.dir)
	left := 0
	for _, e := range entries {
		p := filepath.Join(s.dir, e.Name())
		data, err := os.ReadFile(p)
		if err != nil {
			left++
			continue
		}
		if err := s.store.Put(ctx, strings.ReplaceAll(e.Name(), "__", "/"), data); err != nil {
			left++
			continue
		}
		_ = os.Remove(p)
	}
	return left
}

// Run flushes the spool periodically until ctx is done.
func (s *Spool) Run(ctx context.Context, every time.Duration) {
	t := time.NewTicker(every)
	defer t.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-t.C:
			s.Flush(ctx)
		}
	}
}
