package aster

import (
	"context"
	"os"
	"testing"
)

// Needs a running server: ASTER_URL=http://127.0.0.1:8080 go test ./...
func TestLiveServer(t *testing.T) {
	url := os.Getenv("ASTER_URL")
	if url == "" {
		t.Skip("ASTER_URL not set")
	}
	ctx := context.Background()
	check := func(err error) {
		t.Helper()
		if err != nil {
			t.Fatal(err)
		}
	}
	client := New(url)
	check(client.Health(ctx))
	col, err := client.CreateCollection(ctx, "go-client", 2, "l2")
	check(err)
	defer col.Drop(ctx)
	check(col.Upsert(ctx, Document{ID: "a b", Vector: []float32{1, 0}, Tags: []string{"x"}, Metadata: `say "hi"`}))
	check(col.UpsertBatch(ctx, []Document{{ID: "b", Vector: []float32{0, 1}}, {ID: "c", Vector: []float32{5, 5}}}))

	d, err := col.Get(ctx, "a b")
	check(err)
	if d.Metadata != `say "hi"` || d.Vector[0] != 1 || d.Tags[0] != "x" {
		t.Fatalf("unexpected document %+v", d)
	}
	hits, err := col.Search(ctx, []float32{0, 0.9}, SearchOptions{TopK: 2})
	check(err)
	if len(hits) != 2 || hits[0].ID != "b" {
		t.Fatalf("unexpected hits %+v", hits)
	}
	hits, err = col.Search(ctx, []float32{0, 1}, SearchOptions{TopK: 5, Tags: []string{"x"}})
	check(err)
	if len(hits) != 1 || hits[0].ID != "a b" {
		t.Fatalf("unexpected filtered hits %+v", hits)
	}
	check(col.Flush(ctx))
	check(col.Delete(ctx, "b"))
	if _, err := col.Get(ctx, "b"); !IsNotFound(err) {
		t.Fatalf("want not found, got %v", err)
	}
	if err := col.Upsert(ctx, Document{ID: "bad", Vector: []float32{1}}); err == nil {
		t.Fatal("wrong dimension accepted")
	}
}
