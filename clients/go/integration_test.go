package aster_test

import (
	"context"
	"errors"
	"fmt"
	"os"
	"reflect"
	"testing"

	aster "github.com/cenkcorapci/Aster/clients/go"
)

// Against a running server: ASTER_URL=http://127.0.0.1:8080 go test ./...
// With ASTER_AUTH_URL and ASTER_AUTH_KEY also against one that needs a key.

var ctx = context.Background()

func must(t *testing.T, err error) {
	t.Helper()
	if err != nil {
		t.Fatal(err)
	}
}

func collection(t *testing.T, dimension int, metric string) (*aster.Client, *aster.Collection) {
	t.Helper()
	url := os.Getenv("ASTER_URL")
	if url == "" {
		t.Skip("ASTER_URL not set")
	}
	client := aster.New(url)
	col, err := client.CreateCollection(ctx, "go-"+t.Name(), dimension, metric)
	must(t, err)
	t.Cleanup(func() { must(t, col.Drop(ctx)) })
	return client, col
}

func ids(hits []aster.Hit) []string {
	out := []string{}
	for _, h := range hits {
		out = append(out, h.ID)
	}
	return out
}

func wantHits(t *testing.T, q aster.Query, want ...string) {
	t.Helper()
	hits, err := q.Do(ctx)
	must(t, err)
	if got := ids(hits); !reflect.DeepEqual(got, want) {
		t.Fatalf("got %v, want %v", got, want)
	}
}

func TestRoundTrip(t *testing.T) {
	client, col := collection(t, 2, aster.L2)
	must(t, client.Health(ctx))
	const text = "say \"hi\"\n😀"
	must(t, col.Upsert(ctx, aster.Doc("a b", 1, 0).Tagged("x").WithMetadata(text)))
	must(t, col.UpsertBatch(ctx, []aster.Document{aster.Doc("b", 0, 1), aster.Doc("c", 5, 5).Tagged("x", "y")}))

	d, err := col.Get(ctx, "a b")
	must(t, err)
	if d.Metadata != text || !reflect.DeepEqual(d.Vector, []float32{1, 0}) || d.Tags[0] != "x" {
		t.Fatalf("unexpected document %+v", d)
	}
	q := col.Query(0, 0.9)
	wantHits(t, q.TopK(2).EfSearch(64), "b", "a b")
	tagged := q.Tagged("x")
	wantHits(t, tagged.Tagged("y"), "c")
	wantHits(t, tagged, "a b", "c") // not changed by the line above

	must(t, col.Flush(ctx))
	must(t, col.Delete(ctx, "b"))
	if _, err := col.Get(ctx, "b"); !aster.IsNotFound(err) {
		t.Fatalf("want not found, got %v", err)
	}
}

func TestNewestWriteWins(t *testing.T) {
	_, col := collection(t, 1, aster.L2)
	must(t, col.Upsert(ctx, aster.Document{ID: "a", Vector: []float32{2}, Timestamp: 20}))
	must(t, col.Upsert(ctx, aster.Document{ID: "a", Vector: []float32{1}, Timestamp: 10}))
	d, err := col.Get(ctx, "a")
	must(t, err)
	if d.Vector[0] != 2 {
		t.Fatalf("the older write won: %+v", d)
	}
}

func TestEscapesIDs(t *testing.T) {
	_, col := collection(t, 1, aster.L2)
	for _, id := range []string{"pct%25", "ünï", "a+b", "x?y#z"} {
		must(t, col.Upsert(ctx, aster.Doc(id, 1)))
		d, err := col.Get(ctx, id)
		must(t, err)
		if d.ID != id {
			t.Fatalf("got %q, want %q", d.ID, id)
		}
	}
}

func TestErrors(t *testing.T) {
	client, col := collection(t, 2, aster.Cosine)
	var e *aster.Error
	if err := col.Upsert(ctx, aster.Doc("bad", 1)); !errors.As(err, &e) || e.Status != 400 {
		t.Fatalf("want 400, got %v", err)
	}
	// A batch is written as a whole or not at all.
	if err := col.UpsertBatch(ctx, []aster.Document{aster.Doc("ok", 1, 0), aster.Doc("bad", 1)}); err == nil {
		t.Fatal("bad batch accepted")
	}
	if _, err := col.Get(ctx, "ok"); !aster.IsNotFound(err) {
		t.Fatalf("want not found, got %v", err)
	}
	missing := client.Collection("go-none").Query(1)
	if _, err := aster.SearchAll(ctx, col.Query(1, 0), missing); !aster.IsNotFound(err) {
		t.Fatalf("want not found, got %v", err)
	}
	cancelled, cancel := context.WithCancel(ctx)
	cancel()
	if r := <-col.Query(1, 0).Async(cancelled); !errors.Is(r.Err, context.Canceled) {
		t.Fatalf("want cancelled, got %v", r.Err)
	}
}

func TestConcurrentSearches(t *testing.T) {
	_, col := collection(t, 2, aster.L2)
	docs := make([]aster.Document, 200)
	queries := make([]aster.Query, len(docs))
	for i := range docs {
		docs[i] = aster.Doc(fmt.Sprintf("d%d", i), float32(i), 0)
		queries[i] = col.Query(float32(i), 0).TopK(1)
	}
	must(t, col.UpsertBatch(ctx, docs))
	all, err := aster.SearchAll(ctx, queries...)
	must(t, err)
	for i, hits := range all {
		if hits[0].ID != docs[i].ID {
			t.Fatalf("query %d found %v", i, hits)
		}
	}
	r := <-queries[7].Async(ctx)
	must(t, r.Err)
	if r.Hits[0].ID != "d7" {
		t.Fatalf("found %v", r.Hits)
	}
}

func TestAPIKey(t *testing.T) {
	url := os.Getenv("ASTER_AUTH_URL")
	if url == "" {
		t.Skip("ASTER_AUTH_URL not set")
	}
	var e *aster.Error
	if _, err := aster.New(url).CreateCollection(ctx, "go-auth", 1, aster.L2); !errors.As(err, &e) || e.Status != 401 {
		t.Fatalf("want 401, got %v", err)
	}
	col, err := aster.New(url, aster.WithAPIKey(os.Getenv("ASTER_AUTH_KEY"))).CreateCollection(ctx, "go-auth", 1, aster.L2)
	must(t, err)
	must(t, col.Drop(ctx))
}
