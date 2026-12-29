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

## Configure and manage

```go
products, err := client.CreateCollection(ctx, "products", 384,
	aster.Cosine,                  // L2, Dot, L1, Hamming, Jaccard
	aster.Index(aster.HNSW),       // IVF, Flat
	aster.Encoding(aster.Float32), // Float16, Int8, Binary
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
Changing a collection needs server 1.6.0 or newer; indexes, encodings, several vectors,
`Like`, `Offset` and `MinScore` need 1.7.0.

## Clusters

In a [cluster](https://github.com/cenkcorapci/Aster/blob/main/docs/cluster.md) (server 1.8.0 or
newer), replication and consistency (`one`, `quorum`, `all`) are set per collection, and can be
changed while it is in use:

```go
products, err := client.CreateCollection(ctx, "products", 384, aster.Cosine,
	aster.ReplicationFactor(3), aster.ReadConsistency(aster.ConsistencyOne))
info, err := products.Configure(ctx, aster.ReplicationFactor(2), aster.WriteConsistency(aster.ConsistencyAll))
doc, err := products.WithConsistency(aster.ConsistencyQuorum).Get(ctx, "sku-1") // for one request
cluster, err := client.Cluster(ctx) // the nodes and their state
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
