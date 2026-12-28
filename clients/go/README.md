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

## Configure and manage

```go
products, err := client.CreateCollection(ctx, "products", 384, aster.Cosine,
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
Changing a collection needs server 1.6.0 or newer.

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
