# Tutorial: client libraries

Client libraries for eight languages live in [`clients/`](../../clients). They
talk to `aster serve` over the [HTTP JSON API](http-api.md) and need nothing but
the language's standard library. Each has its own style, but the operations are
the same:

| Operation | What it does |
| --- | --- |
| create a collection | Returns the existing one if the name is taken |
| upsert | Inserts or replaces a document: id, vector, tags, free-text metadata |
| batch upsert | One request for up to 10,000 documents or 16 MiB (server 1.2.0 or newer) |
| get, delete | By id |
| search | The nearest documents, best first |
| info, stats, list | Configuration and live numbers of one collection or all |
| configure | Change limits and the search default while the collection is in use |
| flush, compact, drop | Seal recent writes; merge segments; delete the collection |
| usage, flush all | Totals of the server; flush every collection |

[Configuration and management](#configuration-and-management) explains the settings.

- Scores are always **higher is better**, for every metric.
- `ef search` trades speed for recall; omitted, the collection's default applies.
- Tags on a search keep only documents that carry all of them.
- Writes carry a timestamp in microseconds, now by default. The newest wins.
- Batches are much faster than single writes. A batch is written as a whole or
  not at all.

Start a server to try them:

```bash
aster serve --data-dir /tmp/aster-data --port 8080
```

If the server needs an API key, give it to the client when you create it.

## Python

```bash
pip install aster-client
```

```python
from aster import Client, Document

aster = Client.builder().url("http://127.0.0.1:8080").build()
products = aster.new_collection("products").dimension(3).metric("cosine").create()

products.upsert(
    Document.builder("sku-1").vector([0.1, 0.2, 0.3]).tags("sale").metadata("Lamp").build()
)

for hit in products.query([0.1, 0.2, 0.3]).top_k(5).tags("sale"):
    print(hit.id, hit.score)
```

A query runs when you iterate over it, call `.run()`, or `await` it:

```python
hits = await products.query(vector).top_k(5)
```

Short forms do the same in one call: `products.upsert("sku-1", vector, tags=["sale"])`
and `products.search(vector, top_k=5)`. Vectors may be NumPy arrays.

Configure and manage:

```python
products = (
    aster.new_collection("products")
    .dimension(384)
    .hnsw(m=32, ef_construction=200)
    .limits(max_vectors=1_000_000)
    .create()
)

products.configure(max_vectors=2_000_000, hnsw_ef_search=128)  # while it is in use
products.info()   # {'name': 'products', 'dimension': 384, 'hnsw_m': 32, ...}
products.stats()  # {'vectors_estimate': 0, 'segment_count': 0, ...}
products.flush()
products.compact()

aster.list_collections()
aster.usage()
aster.flush_all()
```

## JavaScript / TypeScript

```bash
npm install @asterdb/client
```

```ts
import { connect, document, metadata, tagged, topK } from "@asterdb/client";

const aster = connect("http://127.0.0.1:8080");
const products = await aster.createCollection("products", 3, "cosine");

await products.upsert(document("sku-1", [0.1, 0.2, 0.3], tagged("sale"), metadata("Lamp")));

const hits = await products.search([0.1, 0.2, 0.3], topK(5), tagged("sale"));
hits.forEach(({ id, score }) => console.log(id, score));
```

There are no classes to extend and nothing to mutate. Documents are plain
objects, options are pure functions, and a collection's functions can be passed
around:

```ts
const inSale = (vector) => products.search(vector, topK(5), tagged("sale"));
await Promise.all(documents.map(products.upsert));
```

Uses the built-in `fetch`: Node 18 or newer, Deno, Bun and browsers.

Configure and manage:

```ts
import { efSearch, hnswEfConstruction, hnswM, maxVectors } from "@asterdb/client";

const products = await aster.createCollection(
  "products", 384, "cosine", hnswM(32), hnswEfConstruction(200), maxVectors(1_000_000));

await products.configure(maxVectors(2_000_000), efSearch(128)); // while it is in use
const { dimension, hnswM: links } = await products.info();
const { vectors, segments } = await products.stats();
await products.flush();
await products.compact();

await aster.listCollections();
await aster.usage();
await aster.flushAll();
```

## Rust

```toml
[dependencies]
aster-client = "1.6"
```

```rust
use aster_client::{Client, Document, Metric};

let aster = Client::new("http://127.0.0.1:8080")?;
let products = aster.create_collection("products", 3).metric(Metric::Cosine).send()?;

products.upsert(&Document::new("sku-1", [0.1, 0.2, 0.3]).tag("sale").metadata("Lamp")).send()?;

for hit in products.search([0.1, 0.2, 0.3]).top_k(5).tag("sale").send()? {
    println!("{} {}", hit.id, hit.score);
}
```

`.send()` blocks. In async code, `.await` the same request; it works on Tokio,
smol or any other runtime:

```rust
let hits = products.search(vector).top_k(5).await?;
```

Awaited requests run on a small pool of background threads. The crate has no
dependencies. Rust's standard library has no TLS, so `https://` URLs need a
feature, which does bring in rustls:

```toml
aster-client = { version = "1.6", features = ["tls"] }
```

Configure and manage:

```rust
use aster_client::Settings;

let settings = Settings::new().hnsw_m(32).hnsw_ef_construction(200).max_vectors(1_000_000);
let products = aster.create_collection("products", 384).settings(settings).send()?;

let changes = Settings::new().max_vectors(2_000_000).hnsw_ef_search(128);
products.configure(changes).send()?; // while it is in use
let info = products.info().send()?;
let stats = products.stats().send()?;
products.flush().send()?;
products.compact().send()?;

let all = aster.list_collections().send()?;
let usage = aster.usage().send()?;
aster.flush_all().send()?;
```

## Go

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

Configure and manage:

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

## Java

Java 17 or newer.

```xml
<dependency>
  <groupId>dev.asterdb</groupId>
  <artifactId>aster-client</artifactId>
  <version>1.6.0</version>
</dependency>
```

```java
import dev.asterdb.*;

AsterClient aster = AsterClient.builder().url("http://127.0.0.1:8080").build();
Collection products = aster.newCollection("products").dimension(3).metric(Metric.COSINE).create();

products.upsert(
    Document.builder("sku-1").vector(0.1f, 0.2f, 0.3f).tag("sale").metadata("Lamp").build());

List<Hit> hits = products.query(0.1f, 0.2f, 0.3f).topK(5).tag("sale").run();
```

Every operation has an `Async` twin that returns a `CompletableFuture`:

```java
products.query(vector).topK(5).runAsync().thenAccept(hits -> hits.forEach(System.out::println));
```

Configure and manage:

```java
Collection products =
    aster.newCollection("products")
        .dimension(384)
        .hnswM(32)
        .hnswEfConstruction(200)
        .maxVectors(1_000_000)
        .create();

products.configure().maxVectors(2_000_000).hnswEfSearch(128).apply(); // while it is in use
CollectionInfo info = products.info();
CollectionStats stats = products.stats();
products.flush();
products.compact();

List<CollectionInfo> all = aster.listCollections();
Usage usage = aster.usage();
aster.flushAll();
```

## Kotlin

JVM 17 or newer, Kotlin 2.1 or newer.

```kotlin
implementation("dev.asterdb:aster-client-kotlin:1.6.0")
```

```kotlin
import dev.asterdb.kotlin.*

val aster = Aster("http://127.0.0.1:8080")
val products = aster.createCollection("products", dimension = 3, metric = Metric.COSINE)

products.upsert("sku-1", floatArrayOf(0.1f, 0.2f, 0.3f)) {
    tag("sale")
    metadata = "Lamp"
}

val hits = products.search(floatArrayOf(0.1f, 0.2f, 0.3f)) {
    topK = 5
    tag("sale")
}
hits.forEach { println("${it.id} ${it.score}") }
```

Everything that talks to the server is a `suspend` function that never blocks a
thread, so searches run at the same time with `async`:

```kotlin
val results = vectors.map { async { products.search(it) } }.awaitAll()
```

Write many documents at once with `products.upsertAll(listOf(document("sku-1", vector), ...))`.
Embeddings that come as a `List<Float>` need `.toFloatArray()`.

Configure and manage:

```kotlin
val products = aster.createCollection("products", dimension = 384) {
    hnswM = 32
    hnswEfConstruction = 200
    maxVectors = 1_000_000
}

products.configure { // while it is in use
    maxVectors = 2_000_000
    hnswEfSearch = 128
}
val info = products.info()
val stats = products.stats()
products.flush()
products.compact()

val all = aster.listCollections()
val usage = aster.usage()
aster.flushAll()
```

## Scala

For Scala 2.13 and 3. Pick the module for your effect:

```scala
libraryDependencies += "dev.asterdb" %% "aster-client-scala" % "1.6.0" // Future
libraryDependencies += "dev.asterdb" %% "aster-client-cats" % "1.6.0"  // cats-effect
libraryDependencies += "dev.asterdb" %% "aster-client-zio" % "1.6.0"   // ZIO
```

```scala
import dev.asterdb.scaladsl._

val aster = AsterClient("http://127.0.0.1:8080")

for {
  products <- aster.createCollection("products", 3, Metric.Cosine)
  _        <- products.upsert(Document("sku-1", Seq(0.1f, 0.2f, 0.3f)).tagged("sale"))
  hits     <- products.search(Query(Seq(0.1f, 0.2f, 0.3f)).top(5).tagged("sale"))
} yield hits
```

`Document` and `Query` are immutable values. The same program works with the
other two modules; only the first line changes:

```scala
val aster = AsterCats[IO]("http://127.0.0.1:8080") // AsterClient[IO]
val aster = AsterZio("http://127.0.0.1:8080")      // errors are typed as AsterException
```

For ZIO there is also `AsterZio.layer(url)`.

Configure and manage:

```scala
val settings = Settings().withHnswM(32).withHnswEfConstruction(200).withMaxVectors(1000000)

for {
  products <- aster.createCollection("products", 384, Metric.Cosine, settings)
  // While it is in use:
  _     <- products.configure(Settings().withMaxVectors(2000000).withHnswEfSearch(128))
  info  <- products.info
  stats <- products.stats
  _     <- products.flush
  _     <- products.compact
  all   <- aster.listCollections
  usage <- aster.usage
  _     <- aster.flushAll
} yield (info, stats, all, usage)
```

## C++

C++20 on Linux and macOS. The client is one header,
[`aster_client.h`](../../clients/cpp/aster_client.h): copy it into your project, or
use CMake:

```cmake
include(FetchContent)
FetchContent_Declare(aster GIT_REPOSITORY https://github.com/cenkcorapci/Aster
                     GIT_TAG v1.6.0 GIT_SHALLOW TRUE SOURCE_SUBDIR clients/cpp)
FetchContent_MakeAvailable(aster)
target_link_libraries(app PRIVATE aster::client)
```

```cpp
#include "aster_client.h"

using namespace aster::client;

Client aster = Client::Builder().Url("http://127.0.0.1:8080").Build();
Collection products = aster.NewCollection("products").Dimension(3).Metric("cosine").Create();

products.Upsert(
    Document::Builder("sku-1").Vector({0.1f, 0.2f, 0.3f}).Tag("sale").Metadata("Lamp").Build());

for (const Hit& hit : products.Query({0.1f, 0.2f, 0.3f}).TopK(5).Tag("sale").Run())
  std::cout << hit.id << ' ' << hit.score << '\n';
```

Every operation has an `Async` twin that returns a `std::future`:

```cpp
std::future<std::vector<Hit>> hits = products.Query(vector).TopK(5).RunAsync();
```

Configure and manage:

```cpp
Collection products = aster.NewCollection("products")
                          .Dimension(384)
                          .HnswM(32)
                          .HnswEfConstruction(200)
                          .MaxVectors(1'000'000)
                          .Create();

products.Configure().MaxVectors(2'000'000).HnswEfSearch(128).Apply();  // while it is in use
CollectionInfo info = products.Info();
CollectionStats stats = products.Stats();
products.Flush();
products.Compact();

std::vector<CollectionInfo> all = aster.ListCollections();
ServerUsage usage = aster.Usage();
aster.FlushAll();
```

C++ has no TLS, so `https://` URLs need OpenSSL: set `ASTER_CLIENT_TLS=ON` in
CMake, or define `ASTER_CLIENT_TLS` and link `-lssl -lcrypto`. In Bazel the
target is `//clients/cpp:aster_client`.

This is the remote client. To run the engine inside your process use
[`aster::Db`](database-management.md).

## Configuration and management

Every client takes these settings when it creates a collection. The names follow
each language's style.

| Setting | Default | Meaning | Change later |
| --- | --- | --- | --- |
| `hnsw_m` | 16 | Links per node of the search graph: more finds more and takes more memory | no |
| `hnsw_ef_construction` | 128 | Effort of building the graph | no |
| `hnsw_ef_search` | 64 | `ef search` of searches that give none | yes |
| `max_vectors` | 0 | Most documents | yes |
| `memory_budget_bytes` | 0 | Most memory for writes that are not on disk yet | yes |
| `max_qps` | 0 | Most searches per second | yes |
| `storage_quota_bytes` | 0 | Largest size of the vectors: count × dimension × 4 bytes | yes |

- A limit of 0 means unlimited. A request over a limit fails with HTTP status 429.
- `configure` needs server 1.6.0 or newer. It takes effect at once, survives a
  restart, and leaves the settings you do not name as they are.
- Creating a collection that exists changes nothing, whatever settings you give. Use
  `configure`. For another dimension, metric or graph, create a new collection.
- `compact` reclaims the space of deleted documents. Flush first to include recent
  deletes, and raise the client's timeout for large collections. The server also
  merges segments on its own, so this is rarely needed.
- Settings of the whole server, such as the write-ahead log and the automatic
  merges, are in its [configuration file](../server-config.md) and need a restart.

## Thrift

`aster serve-rpc` speaks the binary protocol in
[`aster.thrift`](../../aster/rpc/aster.thrift).
`bazel build //clients:thrift_stubs` generates stubs for it; the clients above
do not use them.
