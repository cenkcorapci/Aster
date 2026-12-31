package aster_test

import (
	"context"
	"errors"
	"fmt"
	"math"
	"os"
	"reflect"
	"strings"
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
	if got := ids(hits); !reflect.DeepEqual(got, append([]string{}, want...)) {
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
	wantHits(t, tagged.Tagged("y").FastTags(), "c")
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

func TestConfigurationAndManagement(t *testing.T) {
	url := os.Getenv("ASTER_URL")
	if url == "" {
		t.Skip("ASTER_URL not set")
	}
	client := aster.New(url)
	col, err := client.CreateCollection(ctx, "go-managed", 2, aster.L2,
		aster.HNSWM(8), aster.HNSWEfConstruction(50), aster.MaxVectors(1), aster.StorageQuotaBytes(1e6))
	must(t, err)
	defer func() { must(t, col.Drop(ctx)) }()

	want := aster.CollectionInfo{Name: "go-managed", Dimension: 2, Metric: aster.L2,
		HNSWM: 8, HNSWEfConstruction: 50, HNSWEfSearch: 64, MaxVectors: 1, StorageQuotaBytes: 1e6, VirtualNodes: 1,
		Index: aster.HNSW, Encoding: aster.Float32}
	info, err := col.Info(ctx)
	must(t, err)
	if info != want {
		t.Fatalf("got %+v, want %+v", info, want)
	}
	all, err := client.ListCollections(ctx)
	must(t, err)
	listed := false
	for _, c := range all {
		listed = listed || c == want
	}
	if !listed {
		t.Fatalf("not listed: %+v", all)
	}

	must(t, col.Upsert(ctx, aster.Doc("a", 1, 0)))
	var e *aster.Error
	if err := col.Upsert(ctx, aster.Doc("b", 0, 1)); !errors.As(err, &e) || e.Status != 429 {
		t.Fatalf("want 429, got %v", err)
	}
	want.MaxVectors, want.MaxQPS, want.MemoryBudgetBytes, want.HNSWEfSearch = 0, 1000, 1e8, 100
	want.IVFProbes = 9
	info, err = col.Configure(ctx, aster.MaxVectors(0), aster.MaxQPS(1000), aster.MemoryBudgetBytes(1e8), aster.HNSWEfSearch(100), aster.IVFProbes(9))
	must(t, err)
	if info != want {
		t.Fatalf("got %+v, want %+v", info, want)
	}
	must(t, col.Upsert(ctx, aster.Doc("b", 0, 1)))

	flushed, err := client.FlushAll(ctx)
	must(t, err)
	stats, err := col.Stats(ctx)
	must(t, err)
	if flushed < 1 || stats.BufferedDocuments != 0 {
		t.Fatalf("flushed %d, %+v", flushed, stats)
	}
	must(t, col.Delete(ctx, "a"))
	must(t, col.Flush(ctx))
	must(t, col.Compact(ctx))
	stats, err = col.Stats(ctx)
	must(t, err)
	if stats.Vectors != 1 || stats.Segments != 1 {
		t.Fatalf("not compacted: %+v", stats)
	}
	usage, err := client.Usage(ctx)
	must(t, err)
	if usage.Collections < 1 || usage.Vectors < 1 || usage.Upserts < 2 {
		t.Fatalf("unexpected usage %+v", usage)
	}
}

func TestPagesMinScoreAndLike(t *testing.T) {
	_, col := collection(t, 2, aster.L2)
	must(t, col.UpsertBatch(ctx, []aster.Document{aster.Doc("d0", 0, 0).Tagged("even"),
		aster.Doc("d1", 1, 0), aster.Doc("d2", 2, 0).Tagged("even"), aster.Doc("d3", 3, 0)}))
	q := col.Query(0, 0)
	wantHits(t, q.TopK(2).Offset(1), "d1", "d2")
	wantHits(t, q.MinScore(-1), "d0", "d1")
	wantHits(t, q.MinScore(0), "d0") // 0 is sent
	wantHits(t, col.Like("d0").TopK(2), "d1", "d2")
	wantHits(t, col.Like("d0").Tagged("even"), "d2")
	least := -1.0
	hits, err := col.Search(ctx, []float32{0, 0}, aster.SearchOptions{Offset: 1, MinScore: &least})
	must(t, err)
	if len(hits) != 1 || hits[0] != (aster.Hit{ID: "d1", Score: -1}) {
		t.Fatalf("unexpected hits %+v", hits)
	}
	if _, ok := hits[0].Scores.Get("title"); ok || len(hits[0].Scores.All()) != 0 {
		t.Fatalf("unexpected scores %v", hits[0].Scores)
	}
	if _, err := col.Like("nobody").Do(ctx); !aster.IsNotFound(err) {
		t.Fatalf("want not found, got %v", err)
	}
}

func TestNamedVectors(t *testing.T) {
	url := os.Getenv("ASTER_URL")
	if url == "" {
		t.Skip("ASTER_URL not set")
	}
	client := aster.New(url)
	col, err := client.CreateCollectionWithVectors(ctx, "go-shop", map[string]aster.VectorConfig{
		"title": {Dimension: 2},
		"image": {Dimension: 3, Metric: aster.L2, Index: aster.IVF, Encoding: aster.Int8, IVFLists: 2},
	}, aster.HNSWM(8), aster.HNSWEfSearch(90), aster.MaxVectors(100))
	must(t, err)
	defer func() { must(t, col.Drop(ctx)) }()

	want := map[string]aster.VectorConfig{
		"title": {Dimension: 2, Metric: aster.Cosine, Index: aster.HNSW, Encoding: aster.Float32,
			HNSWM: 8, HNSWEfConstruction: 128, HNSWEfSearch: 90},
		"image": {Dimension: 3, Metric: aster.L2, Index: aster.IVF, Encoding: aster.Int8, IVFLists: 2},
	}
	info, err := col.Info(ctx)
	must(t, err)
	if info.Dimension != 5 || info.Metric != "" || info.MaxVectors != 100 || !reflect.DeepEqual(info.Vectors.All(), want) {
		t.Fatalf("unexpected info %+v", info)
	}
	all, err := client.ListCollections(ctx)
	must(t, err)
	listed := false
	for _, c := range all {
		listed = listed || reflect.DeepEqual(c, info)
	}
	if !listed {
		t.Fatalf("not listed: %+v", all)
	}
	info, err = col.Configure(ctx, aster.IVFProbes(5))
	must(t, err)
	if image, ok := info.Vectors.Get("image"); !ok || image.IVFProbes != 5 {
		t.Fatalf("not configured: %+v", image)
	}

	title := aster.Doc("title").WithVector("title", 1, 0)
	must(t, col.UpsertBatch(ctx, []aster.Document{
		aster.Doc("both").WithVector("title", 1, 0.2).WithVector("image", 1, 0, 0.2).Tagged("x"),
		title.WithMetadata("m"),
		{ID: "image", Vectors: aster.Vectors{"image": {1, 0, 0}}},
	}))
	must(t, col.Upsert(ctx, aster.Doc("far").WithVector("title", -1, 0).WithVector("image", -1, 0, 0).Tagged("x")))
	d, err := col.Get(ctx, "title")
	must(t, err)
	if d.Vector != nil || d.Metadata != "m" || !reflect.DeepEqual(d.Vectors, title.Vectors) {
		t.Fatalf("unexpected document %+v", d)
	}

	near := aster.Vectors{"title": {1, 0}, "image": {1, 0, 0}}
	for _, flushed := range []bool{false, true} {
		if flushed {
			must(t, col.Flush(ctx))
		}
		one := col.QueryVectors(aster.Vectors{"title": {1, 0}})
		wantHits(t, one, "title", "both", "far")
		wantHits(t, one.MinScore(0.9), "title", "both")
		hits, err := col.QueryVectors(near).Do(ctx)
		must(t, err)
		if hits[0].ID != "both" {
			t.Fatalf("unexpected hits %+v", hits)
		}
		for _, h := range hits {
			_, hasTitle := h.Scores.Get("title")
			_, hasImage := h.Scores.Get("image")
			if hasTitle != (h.ID != "image") || hasImage != (h.ID != "title") {
				t.Fatalf("unexpected scores of %s: %v", h.ID, h.Scores.All())
			}
		}
		weighted := col.QueryVectors(near).Weight("image", 3).Weight("title", 1).Fusion(aster.FusionScore)
		wantHits(t, weighted, "both", "image", "far", "title")
		wantHits(t, weighted.Offset(1).TopK(1), "image")
		wantHits(t, col.Like("both").Fields("image").Probes(9), "image", "far")
		wantHits(t, col.Like("both").Tagged("x"), "far")
	}
	var e *aster.Error
	if _, err := col.Query(1, 0).Do(ctx); !errors.As(err, &e) || e.Status != 400 {
		t.Fatalf("want 400, got %v", err)
	}
}

func TestMetricsIndexesAndEncodings(t *testing.T) {
	url := os.Getenv("ASTER_URL")
	if url == "" {
		t.Skip("ASTER_URL not set")
	}
	client := aster.New(url)
	numbers := []aster.Document{aster.Doc("a", 1, 2, 0, 0), aster.Doc("b", -1, 2, 0, 0)}
	bits := []aster.Document{aster.Doc("a", 1, 1, 0, 0), aster.Doc("b", 1, 1, 1, 0)}
	for _, c := range []struct {
		metric, index, encoding string
		settings                []aster.Setting
		docs                    []aster.Document
		best                    float64
	}{
		{aster.L1, aster.IVF, aster.Float16, []aster.Setting{aster.Index(aster.IVF), aster.Encoding(aster.Float16),
			aster.IVFLists(2), aster.IVFProbes(2)}, numbers, 0},
		{aster.Dot, aster.Flat, aster.Int8, []aster.Setting{aster.Index(aster.Flat), aster.Encoding(aster.Int8)}, numbers, 5},
		{aster.L2, aster.HNSW, aster.Int10, []aster.Setting{aster.Encoding(aster.Int10)}, numbers, 0},
		// Only the signs are stored.
		{aster.Cosine, aster.HNSW, aster.Binary, []aster.Setting{aster.Encoding(aster.Binary)}, numbers, 0.67},
		{aster.Hamming, aster.HNSW, aster.Bits, nil, bits, 0},
		{aster.Jaccard, aster.Flat, aster.Bits, []aster.Setting{aster.Index(aster.Flat)}, bits, 1},
	} {
		t.Run(c.metric, func(t *testing.T) {
			col, err := client.CreateCollection(ctx, "go-"+c.metric, 4, c.metric, c.settings...)
			must(t, err)
			defer func() { must(t, col.Drop(ctx)) }()
			info, err := col.Info(ctx)
			must(t, err)
			if info.Metric != c.metric || info.Index != c.index || info.Encoding != c.encoding {
				t.Fatalf("unexpected info %+v", info)
			}
			if c.index == aster.IVF && (info.IVFLists != 2 || info.IVFProbes != 2) {
				t.Fatalf("unexpected info %+v", info)
			}
			must(t, col.UpsertBatch(ctx, c.docs))
			must(t, col.Flush(ctx))
			hits, err := col.Query(c.docs[0].Vector...).Do(ctx)
			must(t, err)
			if !reflect.DeepEqual(ids(hits), []string{"a", "b"}) || math.Abs(hits[0].Score-c.best) > 0.1 {
				t.Fatalf("unexpected hits %+v", hits)
			}
		})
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

func TestMetricsAndFailover(t *testing.T) {
	live := os.Getenv("ASTER_URL")
	if live == "" {
		t.Skip("ASTER_URL not set")
	}
	text, err := aster.New(live).Metrics(ctx)
	must(t, err)
	if !strings.Contains(text, "aster_build_info") {
		t.Fatalf("metrics: %s", text)
	}
	must(t, aster.New("http://127.0.0.1:1", aster.WithURLs("http://127.0.0.1:1", live)).Health(ctx))
	if auth := os.Getenv("ASTER_AUTH_URL"); auth != "" {
		var answer *aster.Error
		_, err := aster.New(auth, aster.WithURLs(auth, live)).Usage(ctx)
		if !errors.As(err, &answer) || answer.Status != 401 {
			t.Fatalf("want 401 from the first address, got %v", err)
		}
	}
}

func TestCluster(t *testing.T) {
	url := os.Getenv("ASTER_CLUSTER_URL")
	if url == "" {
		t.Skip("ASTER_CLUSTER_URL not set")
	}
	client := aster.New(url, aster.WithAPIKey(os.Getenv("ASTER_AUTH_KEY")))
	cluster, err := client.Cluster(ctx)
	must(t, err)
	if !cluster.Enabled || cluster.NodeID != "n1" || len(cluster.Nodes) != 3 || cluster.Nodes[2].ID != "n3" {
		t.Fatalf("unexpected %+v", cluster)
	}
	if !cluster.Settled || cluster.Nodes[2].Datacenter != "east" || cluster.Nodes[2].Rack != "rack3" {
		t.Fatalf("unexpected topology %+v", cluster)
	}
	if err := client.RemoveNode(ctx, "missing", true); !aster.IsNotFound(err) {
		t.Fatalf("want 404, got %v", err)
	}
	col, err := client.CreateCollection(ctx, "go-cluster", 2, aster.L2, aster.Datacenters(map[string]int{"east": 1, "west": 1}),
		aster.WriteConsistency(aster.ConsistencyEachQuorum), aster.ReadConsistency(aster.ConsistencyLocalQuorum))
	must(t, err)
	defer func() { must(t, col.Drop(ctx)) }()
	info, err := col.Info(ctx)
	must(t, err)
	if info.ReplicationFactor != 2 || len(*info.Replicas) != 2 ||
		info.WriteConsistency != "each_quorum" || info.ReadConsistency != "local_quorum" ||
		info.Datacenters == nil || (*info.Datacenters)["east"] != 1 || (*info.Datacenters)["west"] != 1 {
		t.Fatalf("unexpected %+v", info)
	}
	careful := col.WithConsistency(aster.ConsistencyEachQuorum)
	must(t, careful.Upsert(ctx, aster.Doc("a", 1, 0)))
	must(t, careful.UpsertBatch(ctx, []aster.Document{aster.Doc("b", 0, 1)}))
	wantHits(t, careful.Query(1, 0), "a", "b")
	must(t, careful.Delete(ctx, "b"))
	if _, err := careful.Get(ctx, "b"); !aster.IsNotFound(err) {
		t.Fatalf("want 404, got %v", err)
	}
	info, err = col.Configure(ctx, aster.MaxVectors(100), aster.VirtualNodes(2), aster.ReadConsistency(aster.ConsistencyLocalOne))
	must(t, err)
	if info.MaxVectors != 100 || info.ReplicationFactor != 2 || info.ReadConsistency != "local_one" ||
		(info.ResizingTo != 2 && info.VirtualNodes != 2) {
		t.Fatalf("unexpected %+v", info)
	}

	split, err := client.CreateCollection(ctx, "go-parts", 2, aster.Cosine, aster.VirtualNodes(8))
	must(t, err)
	defer func() { must(t, split.Drop(ctx)) }()
	info, err = split.Info(ctx)
	must(t, err)
	if info.VirtualNodes != 8 {
		t.Fatalf("unexpected %+v", info)
	}
	docs := make([]aster.Document, 50)
	for i := range docs {
		docs[i] = aster.Doc(fmt.Sprint(i), 1, float32(i))
	}
	must(t, split.UpsertBatch(ctx, docs))
	wantHits(t, split.Query(1, 0).TopK(3), "0", "1", "2")

	var e *aster.Error
	if _, err := col.WithConsistency("most").Get(ctx, "a"); !errors.As(err, &e) || e.Status != 400 {
		t.Fatalf("want 400, got %v", err)
	}
}
