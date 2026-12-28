# Aster Go client

Client for the [Aster](https://github.com/cenkcorapci/Aster) vector database over the HTTP JSON API of
`aster serve`. Standard library only.

```bash
go get github.com/cenkcorapci/Aster/clients/go
```

```go
import aster "github.com/cenkcorapci/Aster/clients/go"

client := aster.New("http://127.0.0.1:8080")
products, err := client.CreateCollection(ctx, "products", 384, "cosine")

err = products.Upsert(ctx, aster.Document{ID: "doc-1", Vector: vec, Tags: []string{"electronics"}})
err = products.UpsertBatch(ctx, documents)
hits, err := products.Search(ctx, query, aster.SearchOptions{TopK: 10})
```

Batch writes need server 1.2.0 or newer. License: AGPL-3.0-or-later.
