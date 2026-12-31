# Aster Go client

Go client for the [Aster](https://github.com/cenkcorapci/Aster) vector database. No dependencies.

```bash
go get github.com/cenkcorapci/Aster/clients/go
```

```go
import aster "github.com/cenkcorapci/Aster/clients/go"

client := aster.New("http://127.0.0.1:8080")
products, err := client.CreateCollection(ctx, "products", 3, aster.Cosine)

err = products.Upsert(ctx, aster.Doc("sku-1", 0.1, 0.2, 0.3).Tagged("sale").WithMetadata("Lamp"))

hits, err := products.Query(0.1, 0.2, 0.3).TopK(5).Tagged("sale").Do(ctx)
```

Every call blocks and takes a context. To run searches at the same time:

```go
all, err := aster.SearchAll(ctx, products.Query(a...), products.Query(b...))

result := products.Query(vector...).TopK(5).Async(ctx) // <-chan aster.Result
```

## More ways to search

```go
hits, err = products.Like("sku-1").TopK(5).Do(ctx)            // near a stored document
hits, err = products.Query(vector...).Offset(10).Do(ctx)      // next page
hits, err = products.Query(vector...).MinScore(0.7).Do(ctx)   // only good matches
```

## Several vectors per document

```go
shop, err := client.CreateCollectionWithVectors(ctx, "shop", map[string]aster.VectorConfig{
	"title": {Dimension: 384},
	"image": {Dimension: 512, Metric: aster.L2, Index: aster.IVF, Encoding: aster.Int8},
})

err = shop.Upsert(ctx, aster.Doc("sku-1").WithVector("title", title...).WithVector("image", image...))

hits, err := shop.QueryVectors(aster.Vectors{"title": title, "image": image}).Weight("title", 2).Do(ctx)
for _, hit := range hits {
	fmt.Println(hit.ID, hit.Score, hit.Scores.All()) // map[image:-0.2 title:0.93]
}

hits, err = shop.QueryVectors(aster.Vectors{"title": title}).Do(ctx) // only one of them
hits, err = shop.Like("sku-1").Fields("image").Do(ctx)
```

`hit.Scores.Get("title")` returns one of the scores and whether there is one. There
are none when a single vector was searched. `Fusion(aster.FusionScore)` combines the
scores by their mean instead of by rank.

## Columns and full-text search

```go
shop, err := client.CreateCollection(ctx, "shop", 384, aster.Cosine,
	aster.WithColumns(map[string]aster.ColumnConfig{
		"title": {Type: aster.StringColumn, Search: true, Stemmer: aster.StemEnglish,
			Stopwords: []string{aster.EnglishStopwords}},
		"brand": {Type: aster.StringColumn},
		"price": {Type: aster.FloatColumn},
		"terms": {Type: aster.SparseColumn},
	}),
	aster.TTL(30*24*time.Hour)) // vanish after that, unless a document says otherwise

err = shop.Upsert(ctx, aster.Doc("sku-1", vector...).
	WithColumn("title", "Brass desk lamp").WithColumn("brand", "acme").WithColumn("price", 49.5).
	WithColumn("terms", aster.Sparse{17: 0.8, 4211: 0.3}).
	WithTTL(time.Hour))

hits, err := shop.Match("title", "desk lamp").Do(ctx)                                  // words
hits, err = shop.MatchSparse("terms", aster.Sparse{17: 1.2}).Do(ctx)                   // a sparse vector
hits, err = shop.Query(vector...).Match("title", "lamp", aster.MatchWeight(2)).Do(ctx) // both in one

groups, err := shop.Query(vector...).
	Where(aster.Col("price").Lt(60), aster.Col("brand").In("acme", "other")).
	Sort("price").
	GroupBy("brand"). // the best of each
	Aggregate("offers", aster.Count()).
	Aggregate("cheapest", aster.Col("price").Min()).
	Select("title", "price").
	Groups(ctx) // Do returns only the hits
for _, group := range groups {
	cheapest, _ := group.Aggregates.Float("cheapest")
	title, _ := group.Hits[0].Columns.Text("title")
	fmt.Println(group.Value, group.Count, cheapest, title)
}
```

`Int`, `Float`, `Text` and `Sparse` return a value and whether there is one. `Decode` fills a
struct. `WhereAny` takes alternatives, and `Eq(nil)` finds documents without a value. Bignumbers
are strings, or a `*big.Int`, `*big.Rat` or `*big.Float`.
`CreateCollectionWithoutVectors` makes a collection that has only columns.

What the types and settings mean: [columns](https://github.com/cenkcorapci/Aster/blob/main/docs/columns.md)
(server 1.9.0 or newer).

See what is running, and stop it:

```go
client := aster.New(url, aster.WithName("shop-backend"))
running, err := client.Queries(ctx, "shop-backend") // "" for all: ID, Client, RunningMS, ...
err = client.StopQuery(ctx, running[0].ID)
stopped, err := client.StopQueries(ctx, "shop-backend")
```

## Configure and manage

```go
products, err := client.CreateCollection(ctx, "products", 384,
	aster.Cosine,                  // L2, Dot, L1, Hamming, Jaccard
	aster.Index(aster.HNSW),       // IVF, Flat
	aster.Encoding(aster.Float32), // Float16, Int10, Int8, Binary
	aster.HNSWM(32), aster.HNSWEfConstruction(200), aster.MaxVectors(1_000_000))

// While it is in use:
info, err := products.Configure(ctx, aster.MaxVectors(2_000_000), aster.HNSWEfSearch(128))
info, err = products.Info(ctx)
stats, err := products.Stats(ctx)
err = products.Flush(ctx)
err = products.Compact(ctx)

all, err := client.ListCollections(ctx)
usage, err := client.Usage(ctx)
flushed, err := client.FlushAll(ctx)
```

The settings and their limits are in the
[client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md#configuration-and-management).
`IVFLists` and `IVFProbes` tune an `IVF` index, and `Probes` a single query of it.
`Configure` takes only settings that can be changed, which have the type `LiveSetting`.
Changing a collection needs server 1.6.0 or newer; indexes, encodings, several vectors,
`Like`, `Offset` and `MinScore` need 1.7.0.

## Clusters

Set the default consistency when creating a collection. In a cluster, virtual nodes split
a collection into parts with their own replica placement. Aster 1.10.3 supports resizing
those parts, changing replication or consistency defaults, and checking membership.

[Cluster documentation](https://github.com/cenkcorapci/Aster/blob/main/docs/cluster.md)

```go
products, err := client.CreateCollection(ctx, "products", 384, aster.Cosine,
	aster.ReplicationFactor(3), aster.ReadConsistency(aster.ConsistencyOne), aster.VirtualNodes(16))
doc, err := products.WithConsistency(aster.ConsistencyQuorum).Get(ctx, "sku-1") // for one request
cluster, err := client.Cluster(ctx) // the nodes and their state
text, err := client.Metrics(ctx)    // Prometheus text
client = aster.New("http://127.0.0.1:8080", aster.WithURLs("http://127.0.0.1:8080", "http://127.0.0.1:8081"))
```

To change the number of parts of a running collection, configure the new count. Collection info
reports the target in `ResizingTo` while the resize is in progress.

```go
info, err := products.Configure(ctx, aster.VirtualNodes(32))
```

A collection can specify a copy count for each data center. Cluster state reports each
node's data center, rack and membership state. Request consistency also accepts
`local_one`, `local_quorum` and `each_quorum`.

```go
info, err := products.Configure(ctx, aster.Datacenters(map[string]int{"west": 1, "east": 1}))
doc, err := products.WithConsistency(aster.ConsistencyLocalQuorum).Get(ctx, "sku-1")
```

Start draining a node before taking it offline. Poll cluster state until the node leaves.

```go
err = client.RemoveNode(ctx, "node-3", false)
```

## API key and errors

Pass a key with `aster.New(url, aster.WithAPIKey("..."))`. Failures are `*aster.Error` with the HTTP status; `aster.IsNotFound(err)`.

More: [client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md).

## Tests

From a checkout of the repository, against a real server:

```bash
bazel build //aster/cli:aster
./scripts/test-clients.sh go
```

License: AGPL-3.0-or-later.
