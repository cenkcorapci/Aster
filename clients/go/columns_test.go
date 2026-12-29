package aster_test

import (
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math/big"
	"net/http"
	"net/http/httptest"
	"os"
	"reflect"
	"strings"
	"sync"
	"testing"
	"time"

	aster "github.com/cenkcorapci/Aster/clients/go"
)

func server(t *testing.T, opts ...aster.Option) *aster.Client {
	t.Helper()
	url := os.Getenv("ASTER_URL")
	if url == "" {
		t.Skip("ASTER_URL not set")
	}
	return aster.New(url, opts...)
}

func wantStatus(t *testing.T, err error, status int) {
	t.Helper()
	var e *aster.Error
	if !errors.As(err, &e) || e.Status != status {
		t.Fatalf("want %d, got %v", status, err)
	}
}

const big53 = 1<<53 + 1 // not a float64

func shop(t *testing.T) *aster.Collection {
	t.Helper()
	col, err := server(t).CreateCollection(ctx, "go-"+t.Name(), 2, aster.L2, aster.WithColumns(map[string]aster.ColumnConfig{
		"title": {Type: aster.StringColumn, Search: true, Stemmer: aster.StemEnglish,
			Stopwords: []string{aster.EnglishStopwords, "foo bar"}, FoldAccents: aster.Ptr(false), B: aster.Ptr(0.0)},
		"price": {Type: aster.FloatColumn},
		"stock": {Type: aster.IntColumn},
		"debt":  {Type: aster.BigNumberColumn},
		"brand": {Type: aster.StringColumn},
		"notes": {Type: aster.TextColumn},
		"extra": {Type: aster.JSONColumn},
		"terms": {Type: aster.SparseColumn},
	}))
	must(t, err)
	t.Cleanup(func() { must(t, col.Drop(ctx)) })
	must(t, col.Upsert(ctx, aster.Doc("a", 1, 0).
		WithColumn("title", "The desk lamps").WithColumn("price", 9.5).WithColumn("stock", -3).
		WithColumn("debt", big.NewRat(1, 10)).WithColumn("brand", "acme").
		WithColumn("notes", "say \"hi\" \\ <b>&\nİı 😀").
		WithColumn("extra", map[string]any{"k": []any{1, nil, "ü\""}, "n": int64(big53)}).
		WithColumn("terms", aster.Sparse{7: 1.5, 3: 0.5})))
	must(t, col.UpsertBatch(ctx, []aster.Document{
		aster.Doc("b", 2, 0).WithColumn("title", "Lamp").WithColumn("price", 20).WithColumn("brand", "acme").
			WithColumn("stock", int64(big53)).WithColumn("debt", "123456789012345678901234567890.05"),
		{ID: "c", Vector: []float32{3, 0}, Columns: aster.Columns{"title": "chair", "brand": "other", "price": 15}},
		{ID: "d", Vector: []float32{4, 0}, Columns: aster.Columns{"terms": aster.Sparse{3: 2}, "brand": nil}},
	}))
	return col
}

func TestColumnInfo(t *testing.T) {
	info, err := shop(t).Info(ctx)
	must(t, err)
	title, _ := info.Columns.Get("title")
	want := aster.ColumnConfig{Type: "string", Search: true, Tokenizer: aster.TokenizeWord, Stemmer: "english",
		Stopwords: []string{"_english_", "foo bar"}, Lowercase: aster.Ptr(true), FoldAccents: aster.Ptr(false),
		MinLength: 1, MaxLength: 40, K1: aster.Ptr(1.2), B: aster.Ptr(0.0)}
	if !reflect.DeepEqual(title, want) {
		t.Fatalf("got %+v, want %+v", title, want)
	}
	if price, _ := info.Columns.Get("price"); !reflect.DeepEqual(price, aster.ColumnConfig{Type: "float"}) || len(info.Columns.All()) != 8 {
		t.Fatalf("unexpected %+v", info.Columns.All())
	}
	// What it answers can be sent again.
	copied, err := server(t).CreateCollectionWithoutVectors(ctx, "go-copy", info.Columns.All())
	must(t, err)
	defer func() { must(t, copied.Drop(ctx)) }()
	again, err := copied.Info(ctx)
	must(t, err)
	if !reflect.DeepEqual(again.Columns, info.Columns) || again.Dimension != 0 || again.Metric != "" {
		t.Fatalf("got %+v, want %+v", again.Columns.All(), info.Columns.All())
	}
}

func TestColumnValues(t *testing.T) {
	col := shop(t)
	for _, flushed := range []bool{false, true} {
		if flushed {
			must(t, col.Flush(ctx))
		}
		a, err := col.Get(ctx, "a")
		must(t, err)
		hits, err := col.Query(1, 0).TopK(1).Select("*").Do(ctx)
		must(t, err)
		for _, columns := range []*aster.Columns{&a.Columns, hits[0].Columns} {
			var got struct {
				Title, Brand, Notes string
				Price               float64
				Stock               int64
				Debt                *big.Rat
				Terms               aster.Sparse
				Extra               struct {
					K []any
					N int64
				}
			}
			must(t, columns.Decode(&got))
			if got.Title != "The desk lamps" || got.Brand != "acme" || got.Notes != "say \"hi\" \\ <b>&\nİı 😀" ||
				got.Price != 9.5 || got.Stock != -3 || got.Debt.Cmp(big.NewRat(1, 10)) != 0 || got.Extra.N != big53 ||
				!reflect.DeepEqual(got.Extra.K, []any{json.Number("1"), nil, "ü\""}) {
				t.Fatalf("unexpected %+v", got)
			}
			terms, ok := columns.Sparse("terms")
			if !ok || !reflect.DeepEqual(terms, aster.Sparse{3: 0.5, 7: 1.5}) || !reflect.DeepEqual(terms, got.Terms) {
				t.Fatalf("unexpected %v %v", terms, got.Terms)
			}
			if price, ok := columns.Float("price"); !ok || price != 9.5 {
				t.Fatalf("unexpected price %v", price)
			}
			if _, ok := columns.Int("price"); ok {
				t.Fatal("9.5 is an int")
			}
			if _, ok := columns.Int("title"); ok {
				t.Fatal("a title is an int")
			}
			if debt, _ := columns.Text("debt"); debt != "0.1" {
				t.Fatalf("unexpected debt %q", debt)
			}
		}

		// Read and written again, everything stays.
		b, err := col.Get(ctx, "b")
		must(t, err)
		must(t, col.Upsert(ctx, *b))
		b, err = col.Get(ctx, "b")
		must(t, err)
		stock, ok := b.Columns.Int("stock")
		debt, _ := b.Columns.Text("debt")
		if !ok || stock != big53 || debt != "123456789012345678901234567890.05" {
			t.Fatalf("lost digits: %v", b.Columns)
		}
		if _, ok := b.Columns.Get("terms"); ok {
			t.Fatalf("unexpected %v", b.Columns)
		}
		hits, err = col.Query(2, 0).TopK(1).Select("price", "stock").Do(ctx)
		must(t, err)
		if want := (aster.Columns{"price": json.Number("20"), "stock": json.Number("9007199254740993")}); !reflect.DeepEqual(*hits[0].Columns, want) {
			t.Fatalf("unexpected %v", *hits[0].Columns)
		}
	}

	hits, err := col.Query(1, 0).TopK(1).Do(ctx)
	must(t, err)
	if hits[0] != (aster.Hit{ID: "a"}) {
		t.Fatalf("unexpected %+v", hits[0])
	}
	if _, ok := hits[0].Columns.Int("stock"); ok || hits[0].Columns.All() != nil {
		t.Fatal("columns that were not selected")
	}
	var nothing struct{ Title string }
	must(t, hits[0].Columns.Decode(&nothing))

	wantStatus(t, col.Upsert(ctx, aster.Doc("x", 1, 0).WithColumn("nope", 1)), 400)
	wantStatus(t, col.Upsert(ctx, aster.Doc("x", 1, 0).WithColumn("stock", 1.5)), 400)
	if err := col.Upsert(ctx, aster.Doc("x", 1, 0).WithColumn("debt", big.NewRat(1, 3))); err == nil {
		t.Fatal("a third has no decimal form")
	}
	for i, n := range []any{new(big.Int).Exp(big.NewInt(10), big.NewInt(30), nil), *big.NewFloat(1e30)} {
		must(t, col.Upsert(ctx, aster.Doc("big", 9, 9).WithColumn("debt", n)))
		d, err := col.Get(ctx, "big")
		must(t, err)
		if debt, _ := d.Columns.Text("debt"); debt != "1"+strings.Repeat("0", 30) {
			t.Fatalf("%d: unexpected %q", i, debt)
		}
	}
}

func TestMatch(t *testing.T) {
	col := shop(t)
	wantHits(t, col.Match("title", "the lamp"), "a", "b") // the same score: B is 0
	wantHits(t, col.Match("title", "desk lamp", aster.MatchAll()), "a")
	wantHits(t, col.Match("title", "say \"nothing\" ü"))
	wantHits(t, col.MatchSparse("terms", aster.Sparse{3: 1}), "d", "a")
	wantHits(t, col.MatchSparse("terms", aster.Sparse{3: 1}).Match("title", "chair", aster.MatchWeight(9)).TopK(1), "c")

	near := col.Query(1, 0)
	hits, err := near.Match("title", "chair", aster.MatchWeight(3)).VectorWeight(0.5).Do(ctx)
	must(t, err)
	_, vector := hits[0].Scores.Get("vector")
	_, title := hits[0].Scores.Get("title")
	if hits[0].ID != "c" || !vector || !title {
		t.Fatalf("unexpected %+v %v", hits, hits[0].Scores.All())
	}
	wantHits(t, near.TopK(1), "a") // not changed by the lines above
	wantHits(t, col.Like("a").Match("title", "chair", aster.MatchWeight(5)).TopK(1), "c")
	_, err = col.Match("brand", "acme").Do(ctx)
	wantStatus(t, err, 400)

	texts, err := server(t).CreateCollectionWithoutVectors(ctx, "go-texts", map[string]aster.ColumnConfig{
		"body": {Type: aster.TextColumn, Search: true, Tokenizer: aster.TokenizePrefix, MinPrefix: 3},
	})
	must(t, err)
	defer func() { must(t, texts.Drop(ctx)) }()
	must(t, texts.Upsert(ctx, aster.Doc("1").WithColumn("body", "Hello world")))
	must(t, texts.UpsertBatch(ctx, []aster.Document{aster.Doc("2").WithColumn("body", "worldly").Tagged("t"), aster.Doc("3")}))
	wantHits(t, texts.Match("body", "wor").Tagged("t"), "2")
	wantHits(t, texts.Match("body", "wo"))
	d, err := texts.Get(ctx, "1")
	must(t, err)
	if d.Vector != nil || d.Vectors != nil {
		t.Fatalf("unexpected %+v", d)
	}
}

func TestRefine(t *testing.T) {
	col := shop(t)
	near := col.Query(1, 0)
	price, brand := aster.Col("price"), aster.Col("brand")
	for _, flushed := range []bool{false, true} {
		if flushed {
			must(t, col.Flush(ctx))
		}
		wantHits(t, near.Where(price.Lt(16)), "a", "c")
		wantHits(t, near.Where(price.Gt(9.5), price.Lte(20), brand.Eq("acme")), "b")
		wantHits(t, near.Where(price.Gte(15)).Where(brand.Ne("acme")), "c")
		wantHits(t, near.Where(), "a", "b", "c", "d")
		wantHits(t, near.Where(brand.In("other", "acme")), "a", "b", "c")
		wantHits(t, near.Where(brand.In()))
		wantHits(t, near.Where(brand.NotIn("other")), "a", "b")
		wantHits(t, near.Where(brand.Eq(nil)), "d")
		wantHits(t, near.Where(brand.Ne(nil)), "a", "b", "c")
		wantHits(t, near.Where(aster.Col("extra").Eq(nil)), "b", "c", "d")
		wantHits(t, near.Where(aster.Col("title").Contains("amp")), "a", "b")
		wantHits(t, near.Where(aster.Col("title").Prefix("Lamp")), "b")
		wantHits(t, near.Where(aster.Col("notes").Contains("say \"hi\" \\ <b>&\nİı 😀")), "a")
		wantHits(t, near.Where(aster.Col("stock").Eq(big53)), "b")
		wantHits(t, near.Where(aster.Col("stock").Eq(big53-1)))
		wantHits(t, near.Where(aster.Col("debt").Eq(big.NewRat(1, 10))), "a")
		wantHits(t, near.Where(aster.Col("debt").In(big.NewRat(1, 10), "123456789012345678901234567890.05")), "a", "b")
		either := near.WhereAny(aster.And(brand.Eq("other")), aster.And(brand.Eq(nil)))
		wantHits(t, either, "c", "d")
		wantHits(t, either.Where(price.Eq(15)), "c")
		wantHits(t, either, "c", "d") // not changed by the line above
		wantHits(t, either.WhereAny(aster.And(price.Eq(15)), aster.And(aster.Col("terms").Eq(nil))), "c")

		wantHits(t, near.Sort("-price"), "b", "c", "a", "d")
		wantHits(t, near.Sort("brand", "-price"), "b", "a", "c", "d")
		wantHits(t, near.Sort("-price").Candidates(2), "b", "a")

		grouped := near.GroupBy("brand").Aggregate("n", aster.Count()).Aggregate("cheapest", price.Min()).
			Aggregate("mean", price.Avg()).Aggregate("debt", aster.Col("debt").Sum()).
			Aggregate("stock", aster.Col("stock").Max()).Aggregate("titles", aster.Col("title").Count())
		wantHits(t, grouped, "a", "c", "d")
		groups, err := grouped.GroupSize(2).Groups(ctx)
		must(t, err)
		if len(groups) != 3 || groups[0].Value != "acme" || groups[1].Value != "other" || groups[2].Value != nil {
			t.Fatalf("unexpected %+v", groups)
		}
		if !reflect.DeepEqual(ids(groups[0].Hits), []string{"a", "b"}) || !reflect.DeepEqual(ids(groups[1].Hits), []string{"c"}) ||
			!reflect.DeepEqual(ids(groups[2].Hits), []string{"d"}) || groups[0].Count != 2 {
			t.Fatalf("unexpected %+v", groups)
		}
		n, _ := groups[0].Aggregates.Int("n")
		titles, _ := groups[2].Aggregates.Int("titles")
		cheapest, _ := groups[0].Aggregates.Float("cheapest")
		mean, _ := groups[0].Aggregates.Float("mean")
		debt, _ := groups[0].Aggregates.Text("debt")
		stock, _ := groups[0].Aggregates.Int("stock")
		if n != 2 || titles != 0 || cheapest != 9.5 || mean != 14.75 || debt != "123456789012345678901234567890.15" || stock != big53 {
			t.Fatalf("unexpected %+v", groups[0].Aggregates)
		}
		if _, ok := groups[2].Aggregates.Float("cheapest"); ok {
			t.Fatalf("unexpected %+v", groups[2].Aggregates)
		}

		// Numbers that group keep their digits too.
		groups, err = near.Where(aster.Col("stock").Gt(0)).GroupBy("stock").Groups(ctx)
		must(t, err)
		if len(groups) != 1 || groups[0].Value != json.Number("9007199254740993") {
			t.Fatalf("unexpected %+v", groups)
		}
		groups, err = near.TopK(1).Aggregate("n", aster.Count()).Groups(ctx)
		must(t, err)
		if len(groups) != 1 || groups[0].Value != nil || groups[0].Count != 4 || !reflect.DeepEqual(ids(groups[0].Hits), []string{"a"}) {
			t.Fatalf("unexpected %+v", groups)
		}
		groups, err = near.Groups(ctx)
		must(t, err)
		if len(groups) != 0 {
			t.Fatalf("unexpected %+v", groups)
		}
		r := <-near.GroupBy("brand").Async(ctx)
		must(t, r.Err)
		if len(r.Hits) != 3 || len(r.Groups) != 3 {
			t.Fatalf("unexpected %+v", r)
		}
	}
	_, err := near.Where(aster.Col("nope").Eq(1)).Do(ctx)
	wantStatus(t, err, 400)
	for _, q := range []aster.Query{near.WhereAny(), near.WhereAny(aster.And()), near.Where(price.Ne(1), price.Ne(2))} {
		if _, err := q.Do(ctx); err == nil {
			t.Fatal("a filter that filters nothing, or half")
		}
	}
}

func TestTimeToLive(t *testing.T) {
	col, err := server(t).CreateCollection(ctx, "go-ttl", 1, aster.L2, aster.TTL(time.Hour))
	must(t, err)
	defer func() { must(t, col.Drop(ctx)) }()
	info, err := col.Info(ctx)
	must(t, err)
	if info.TTLSeconds != 3600 {
		t.Fatalf("unexpected %+v", info)
	}
	must(t, col.UpsertBatch(ctx, []aster.Document{aster.Doc("hour", 1), aster.Doc("short", 2).WithTTL(time.Millisecond)}))
	must(t, col.Upsert(ctx, aster.Doc("stays", 3).WithTTL(0)))
	stays, err := col.Get(ctx, "stays")
	must(t, err)
	hour, err := col.Get(ctx, "hour")
	must(t, err)
	if stays.ExpiresAt != 0 || hour.ExpiresAt/1e6-hour.Timestamp/1e6 != 3600 {
		t.Fatalf("unexpected %+v %+v", stays, hour)
	}
	info, err = col.Configure(ctx, aster.TTL(0))
	must(t, err)
	if info.TTLSeconds != 0 {
		t.Fatalf("unexpected %+v", info)
	}
	time.Sleep(1100 * time.Millisecond)
	if _, err := col.Get(ctx, "short"); !aster.IsNotFound(err) {
		t.Fatalf("want not found, got %v", err)
	}
	wantHits(t, col.Query(0), "hour", "stays")
	wantStatus(t, col.Upsert(ctx, aster.Doc("x", 1).WithTTL(-time.Millisecond)), 400)
}

func TestQueries(t *testing.T) {
	const name = "go tests+ü&"
	client := server(t, aster.WithName(name))
	if stopped, err := client.StopQueries(ctx, "nobody"); err != nil || stopped != 0 {
		t.Fatalf("stopped %d, %v", stopped, err)
	}
	if err := client.StopQuery(ctx, "no/thing"); !aster.IsNotFound(err) {
		t.Fatalf("want not found, got %v", err)
	}

	// Slow to look through, as all of it is in memory.
	col, err := client.CreateCollectionWithoutVectors(ctx, "go-slow", map[string]aster.ColumnConfig{
		"body": {Type: aster.TextColumn, Search: true},
	})
	must(t, err)
	defer func() { must(t, col.Drop(ctx)) }()
	docs := make([]aster.Document, 10_000)
	for i := range docs {
		docs[i] = aster.Doc(fmt.Sprint(i)).WithColumn("body", "one two three four five six seven")
	}
	must(t, col.UpsertBatch(ctx, docs))

	done, stopped := make(chan struct{}), make(chan struct{}, 1000)
	var wg sync.WaitGroup
	for i := 0; i < 4; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for {
				select {
				case <-done:
					return
				default:
				}
				_, err := col.Match("body", "one two three").TopK(1000).Do(ctx)
				var e *aster.Error
				if errors.As(err, &e) && e.Status == 499 {
					select {
					case stopped <- struct{}{}:
					default:
					}
				} else if err != nil {
					t.Error(err)
					return
				}
			}
		}()
	}
	defer wg.Wait()
	defer close(done)
	var listed, one, all bool
	for end := time.Now().Add(20 * time.Second); !(listed && one && all && len(stopped) > 0); {
		if time.Now().After(end) {
			t.Fatalf("listed %v, stopped one %v, all %v, seen %d", listed, one, all, len(stopped))
		}
		queries, err := client.Queries(ctx, name)
		must(t, err)
		for _, q := range queries {
			if q.Client != name || q.Collection != "go-slow" || q.Operation != "search" || q.ID == "" {
				t.Fatalf("unexpected %+v", q)
			}
			listed = true
			if err := client.StopQuery(ctx, q.ID); err == nil {
				one = true
			} else if !aster.IsNotFound(err) {
				t.Fatal(err)
			}
		}
		n, err := client.StopQueries(ctx, name)
		must(t, err)
		all = all || n > 0
		others, err := client.Queries(ctx, "somebody else")
		must(t, err)
		if len(others) != 0 {
			t.Fatalf("unexpected %+v", others)
		}
		_, err = client.Queries(ctx, "")
		must(t, err)
	}
}

// What is sent, without a server.
func TestRequests(t *testing.T) {
	var body, name string
	fake := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		data, _ := io.ReadAll(r.Body)
		body, name = string(data), r.Header.Get("X-Aster-Client")
		fmt.Fprint(w, `{"hits":[]}`)
	}))
	defer fake.Close()
	col := aster.New(fake.URL, aster.WithName("me")).Collection("c")
	want := func(err error, sent string) {
		t.Helper()
		must(t, err)
		if body != sent || name != "me" {
			t.Fatalf("%q sent %s, want %s", name, body, sent)
		}
	}
	want(col.Upsert(ctx, aster.Document{ID: "a", Vector: []float32{1}, ExpiresAt: 5}), `{"id":"a","vector":[1]}`)
	want(col.Upsert(ctx, aster.Doc("a", 1).WithTTL(1500*time.Millisecond)), `{"id":"a","vector":[1],"ttl_seconds":2}`)
	want(col.UpsertBatch(ctx, nil), `{"docs":[]}`)
	want(col.Upsert(ctx, aster.Doc("a").WithColumn("s", aster.Sparse{9: 1, 1: 2}).WithColumn("e", aster.Sparse{}).
		WithColumn("n", (*big.Int)(nil))),
		`{"id":"a","columns":{"e":{"indices":[],"values":[]},"n":null,"s":{"indices":[1,9],"values":[2,1]}}}`)
	_, err := col.Match("t", "", aster.MatchWeight(0)).Do(ctx)
	want(err, `{"match":[{"column":"t","text":"","weight":0}]}`)
	_, err = col.Query(1).Where(aster.Col("a").Gt(1), aster.Col("a").Lt(5), aster.Col("b").In()).Do(ctx)
	want(err, `{"vector":[1],"refine":{"where":{"a":{"gt":1,"lt":5},"b":{"in":[]}}}}`)
}
