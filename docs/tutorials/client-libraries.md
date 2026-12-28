# Tutorial: client libraries

Seven clients live in [`clients/`](../../clients). They all talk to
`aster serve` over the [HTTP JSON API](http-api.md) and share one shape:

```
client(url, api key?)
  ├─ createCollection(name, dimension, metric)   existing one is returned
  └─ collection(name)
        ├─ upsert(id, vector, tags?, metadata?, timestamp?)
        ├─ upsertBatch(documents)                 server 1.2.0 or newer
        ├─ get(id) / delete(id)
        ├─ search(vector, topK?, efSearch?, tags?)
        └─ flush() / drop()
```

- Scores are always **higher is better**, for every metric.
- `efSearch` trades speed for recall; omitted, the collection's default applies.
- `tags` on a search keep only documents that carry all of them.
- A batch is limited to 16 MiB and 10,000 documents with distinct ids. It is
  much faster than single writes: one request and one log write for all rows.

Packages reach the registries with each release tag; see
[publishing](../publishing.md). Until the first upload to a registry, build from
the checkout.

Start a server to try them:

```bash
aster serve --data-dir /tmp/aster-data --port 8080
```

## Python

```bash
pip install aster-client
```

```python
from aster import Client

client = Client(base_url="http://127.0.0.1:8080")
products = client.create_collection("products", 384, metric="cosine")

products.upsert("doc-1", vector, tags=["electronics"])
products.upsert_batch([{"id": "doc-2", "vector": vector2}])
hits = products.search(query, top_k=10, ef_search=128)
```

`seeds=["host:8080", ...]` instead of `base_url` tries several servers in order.

## JavaScript / TypeScript

```bash
npm install @aster-db/client
```

```ts
import { AsterClient } from "@aster-db/client";

const client = new AsterClient({ url: "http://127.0.0.1:8080" });
const products = await client.createCollection("products", { dimension: 384 });

await products.upsert({ id: "doc-1", vector, tags: ["electronics"] });
await products.upsertBatch(documents);
const hits = await products.search(query, { topK: 10, efSearch: 128 });
```

## Rust

```toml
[dependencies]
aster-client = "1.2"
```

```rust
use aster_client::{Client, Document, Metric, SearchOptions};

let client = Client::new("http://127.0.0.1:8080");
let products = client.create_collection("products", 384, Metric::Cosine)?;

products.upsert(&Document {
    tags: vec!["electronics".into()],
    ..Document::new("doc-1", vector)
})?;
products.upsert_batch(&documents)?;
let hits = products.search(&query, &SearchOptions { top_k: Some(10), ..Default::default() })?;
```

## Go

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

## Java

Java 17 or newer.

```xml
<dependency>
  <groupId>io.github.cenkcorapci</groupId>
  <artifactId>aster-client</artifactId>
  <version>1.2.0</version>
</dependency>
```

```java
AsterClient client = new AsterClient("http://127.0.0.1:8080");
AsterClient.Collection products = client.createCollection("products", 384, "cosine");

products.upsert(new Document("doc-1", vector, List.of("electronics"), "free text"));
products.upsertBatch(documents);
List<Hit> hits = products.search(query, SearchOptions.topK(10).withEfSearch(128));
```

## Scala

Built with 2.13, usable from Scala 3. Wraps the Java client in `Future`s.

```scala
libraryDependencies += "io.github.cenkcorapci" % "aster-client-scala_2.13" % "1.2.0"
```

```scala
import io.github.cenkcorapci.aster.scaladsl._

val client = AsterClient("http://127.0.0.1:8080")
for {
  products <- client.createCollection("products", 384)
  _        <- products.upsert(Document("doc-1", vector, tags = Seq("electronics")))
  hits     <- products.search(query, topK = 10)
} yield hits
```

## C++

```cpp
#include "aster/client/aster_client.h"

aster::client::Client client({.host = "127.0.0.1", .port = 8080});
auto products = client.CreateCollection("products", 384);

products.Upsert({.id = "doc-1", .vector = vec, .tags = {"electronics"}});
products.UpsertBatch(documents);
auto hits = products.Search(query, {.top_k = 10});
```

Bazel target `//clients/cpp:aster_client`. Plain sockets, no TLS. This is the
remote client; to run the engine inside your process use
[`aster::Db`](database-management.md).

## Thrift

`aster serve-rpc` speaks the binary protocol in
[`aster.thrift`](../../aster/rpc/aster.thrift).
`bazel build //clients:thrift_stubs` generates stubs for it; the clients above
do not use them.
