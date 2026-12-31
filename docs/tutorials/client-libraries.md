# Tutorial: client libraries

Client libraries for eight languages live in [`clients/`](../../clients). They
talk to `aster serve` over the [HTTP JSON API](http-api.md) and need nothing but
the language's standard library. Each has its own style, but the operations are
the same:

| Operation | What it does |
| --- | --- |
| create a collection | Returns the existing one if the name is taken |
| upsert | Inserts or replaces a document: id, vector or several named ones, tags, free-text metadata |
| batch upsert | One request for up to 10,000 documents or 16 MiB (server 1.2.0 or newer) |
| get, delete | By id |
| search | The nearest documents to a vector, to several at once, or to a stored document; best first |
| match, refine | Find words or sparse vectors in [columns](#columns-and-full-text-search); filter, sort and group what was found (1.9.0 or newer) |
| queries | See and stop running searches (1.9.0 or newer) |
| info, stats, list | Configuration and live numbers of one collection or all |
| configure | Change limits and the search default while the collection is in use |
| flush, compact, drop | Seal recent writes; merge segments; delete the collection |
| usage, flush all | Totals of the server; flush every collection |
| metrics | The Prometheus text of the server |
| cluster | The nodes of a [cluster](../cluster.md) and their state (server 1.8.0 or newer) |

[Configuration and management](#configuration-and-management) explains the settings.

- Scores are always **higher is better**, for every metric.
- `ef search` trades speed for recall; omitted, the collection's default applies. For
  collections with an `ivf` index that is `probes`.
- `offset` skips the best hits, for the next page. `min score` leaves out weak ones.
- Several named vectors per document, search by document, `offset`, `min score`, indexes
  and encodings need client and server 1.7.0 or newer. What they mean is in the
  [HTTP API tutorial](http-api.md#several-vectors-per-document).
- Tags on a search keep only documents that carry all of them. Such a search is exact.
  `fast tags` lets it use an `hnsw` index, which is faster when many documents carry them and
  may miss one (client and server 1.10.0 or newer): `fast_tags()` in Python and Rust,
  `fastTags()` in JavaScript and Java, `fastTags = true` in Kotlin, `FastTags()` in Go and C++,
  `taggedFast("sale")` in Scala.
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

### Python: columns and full-text search

```python
shop = (
    aster.new_collection("shop")
    .dimension(384)
    .column("title", "string", search=True, stemmer="english", stopwords="english")
    .column("brand", "string")
    .column("price", "float")
    .column("terms", "sparse")
    .ttl(timedelta(days=30))  # vanish after that, unless a document says otherwise
    .create()
)

shop.upsert(
    Document.builder("sku-1").vector(vector)
    .columns(title="Brass desk lamp", brand="acme", price=49.5, terms={17: 0.8, 4211: 0.3})
    .ttl(3600)
    .build()
)

shop.match("title", "desk lamp")                          # words
shop.match("terms", {17: 1.2})                            # a sparse vector
shop.query(vector).match("title", "lamp", weight=2)       # both in one

offers = (
    shop.query(vector)
    .where(price={"lt": 60}, brand=["acme", "other"])
    .sort("price")
    .group_by("brand")                                    # the best of each
    .aggregate(offers="count", cheapest="min:price")
    .select("title", "price")
    .run()
)
for group in offers.groups:
    print(group.value, group.aggregates, group.hits[0].columns)
```

See what is running, and stop it:

```python
aster = Client.builder().url(url).name("shop-backend").build()
aster.queries()                     # [{'id': ..., 'client': 'shop-backend', 'running_ms': 812, ...}]
aster.stop_queries("shop-backend")
```

### Python: more ways to search

```python
products.like("sku-1").top_k(5)          # near a stored document
products.query(vector).offset(10)        # next page
products.query(vector).min_score(0.7)    # only good matches
```

### Python: several vectors per document

```python
shop = (
    aster.new_collection("shop")
    .vector("title", dimension=384)
    .vector("image", dimension=512, metric="l2", index="ivf", encoding="int8")
    .create()
)

shop.upsert(
    Document.builder("sku-1").vector("title", title).vector("image", image).build()
)

for hit in shop.query({"title": title, "image": image}).weights({"title": 2}):
    print(hit.id, hit.score, hit.scores)  # {'title': 0.93, 'image': -0.2}

shop.query({"title": title})              # only one of them
shop.like("sku-1").fields("image")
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

### JavaScript / TypeScript: columns and full-text search

```ts
import {
  aggregate, columns, document, groupBy, match, select, sort, sparse, ttlSeconds, values, weight, where,
} from "@asterdb/client";

const shop = await aster.createCollection("shop", 384, "cosine",
  columns({
    title: { type: "string", search: true, stemmer: "english", stopwords: "english" },
    brand: "string",
    price: "float",
    terms: "sparse",
  }),
  ttlSeconds(30 * 86_400));  // vanish after that, unless a document says otherwise

await shop.upsert(document("sku-1", vector,
  values({ title: "Brass desk lamp", brand: "acme", price: 49.5, terms: sparse({ 17: 0.8, 4211: 0.3 }) }),
  ttlSeconds(3600)));

await shop.search(match("title", "desk lamp"));                     // words
await shop.search(match("terms", sparse({ 17: 1.2 })));             // a sparse vector
await shop.search(vector, weight(0.5), match("title", "lamp", { all: true })); // both in one

const offers = await shop.search(vector,
  where({ price: { lt: 60 }, brand: ["acme", "other"] }),
  sort("price"),
  groupBy("brand"),                                                 // the best of each
  aggregate({ offers: "count", cheapest: { min: "price" } }),
  select("title", "price"));
for (const { value, aggregates, hits } of offers.groups) {
  console.log(value, aggregates, hits[0]?.columns);
}
```

The result is a list of hits as always, and has `groups` as well. A collection with columns
needs no vectors: `createCollection("texts", columns({ body: { type: "text", search: true } }))`,
and `document("1", values({ body: "Hello" }))`.

A `number` is exact up to 2^53. Write larger integers as `bigint`, such as `values({ stock: 2n ** 60n })`.
They are read as `bigint` too, in `json` and `float` columns as well, and smaller ones as `number`.
A `bignumber` is read as a string.

See what is running, and stop it:

```ts
const aster = connect(url, { name: "shop-backend" });
await aster.queries("shop-backend");      // [{ id, client: "shop-backend", collection, operation, runningMs: 812 }]
await aster.stopQueries("shop-backend");  // how many
```

### JavaScript / TypeScript: more ways to search

```ts
import { like, minScore, offset } from "@asterdb/client";

await products.search(like("sku-1"), topK(5));   // near a stored document
await products.search(vector, offset(10));       // next page
await products.search(vector, minScore(0.7));    // only good matches
```

### JavaScript / TypeScript: several vectors per document

```ts
import { fields, fusion, weights } from "@asterdb/client";

const shop = await aster.createCollection("shop", {
  title: { dimension: 384 },
  image: { dimension: 512, metric: "l2", index: "ivf", encoding: "int8" },
});

await shop.upsert(document("sku-1", { title, image }, tagged("sale")));

const both = await shop.search({ title, image }, weights({ title: 2 }));
both.forEach(({ id, score, scores }) => console.log(id, score, scores)); // { title: 0.93, image: -0.2 }

await shop.search({ title });                    // only one of them
await shop.search({ title, image }, fusion("score"));
await shop.search(like("sku-1"), fields("image"));
```

`scores` is there when several vectors were searched. The types refuse options that
do not fit, such as `weights` in a search near a single unnamed vector.

## Rust

```toml
[dependencies]
aster-client = "1.10"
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
aster-client = { version = "1.10", features = ["tls"] }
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

### Rust: columns and full-text search

```rust
use aster_client::{Aggregate, Column, ColumnType, Filter, Match, SparseVector, Stemmer};
use std::time::Duration;

let title = Column::new(ColumnType::String).stemmer(Stemmer::English).stopwords(["_english_"]);
let shop = aster
    .create_collection("shop", 384)
    .column("title", title) // Column::new(...).search() for the usual settings
    .column("brand", ColumnType::String)
    .column("price", ColumnType::Float)
    .column("terms", ColumnType::Sparse)
    .settings(Settings::new().ttl(Duration::from_secs(30 * 86400))) // vanish after that
    .send()?;

let lamp = Document::new("sku-1", vector.clone())
    .column("title", "Brass desk lamp")
    .column("brand", "acme")
    .column("price", 49.5)
    .column("terms", SparseVector::from([(17, 0.8), (4211, 0.3)]))
    .ttl(Duration::from_secs(3600)); // unless a document says otherwise
shop.upsert(&lamp).send()?;

shop.matching(Match::text("title", "desk lamp").all()).send()?; // words
shop.matching(Match::sparse("terms", [(17, 1.2)])).send()?; // a sparse vector
let words = Match::text("title", "lamp").weight(2.0);
shop.search(vector.clone()).matching(words).send()?; // both in one

let offers = shop
    .search(vector)
    .filter(Filter::new().lt("price", 60).one_of("brand", ["acme", "other"]))
    .sort("price")
    .select(["title", "price"])
    .group_by("brand") // the best of each
    .aggregate("offers", Aggregate::count())
    .aggregate("cheapest", Aggregate::min("price"))
    .send()?;
for group in offers {
    println!("{:?} {:?} {:?}", group.value, group.aggregates, group.hits[0].columns);
}
```

With `group_by` or `aggregate` a search returns groups, otherwise hits as always. Columns are read
as `Value`, with `as_str()`, `as_i64()`, `as_f64()`, `as_sparse()` and more. Bignumbers are strings,
so that they stay exact. `Value::from_json` and `to_json` convert any other JSON. For a collection
without vectors there are `create_collection_with_columns` and `Document::with_columns`.

See what is running, and stop it:

```rust
let aster = Client::builder(url).name("shop-backend").build()?;
for query in aster.queries().send()? {
    println!("{} {} {} ms", query.id, query.client, query.running_ms);
}
aster.stop_queries("shop-backend").send()?; // or stop_query(&id)
```

### Rust: more ways to search

```rust
products.like("sku-1").top_k(5).send()?; // near a stored document
products.search(vector.clone()).offset(10).send()?; // next page
products.search(vector).min_score(0.7).send()?; // only good matches
```

### Rust: several vectors per document

```rust
use aster_client::{Encoding, Index, VectorConfig};

let pictures = VectorConfig::new(512).metric(Metric::L2).index(Index::Ivf).encoding(Encoding::Int8);
let shop = aster
    .create_collection_with_vectors("shop")
    .vector("title", VectorConfig::new(384))
    .vector("image", pictures)
    .send()?;

let lamp = Document::with_vectors("sku-1").vector("title", title.clone());
shop.upsert(&lamp.vector("image", image.clone())).send()?;

let near = shop.search_in("title", title.clone()).vector("image", image);
for hit in near.weight("title", 2.0).send()? {
    println!("{} {} {:?}", hit.id, hit.score, hit.scores); // {"image": -0.2, "title": 0.93}
}

shop.search_in("title", title).send()?; // only one of them
shop.like("sku-1").field("image").send()?;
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

### Go: columns and full-text search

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

See what is running, and stop it:

```go
client := aster.New(url, aster.WithName("shop-backend"))
running, err := client.Queries(ctx, "shop-backend") // "" for all: ID, Client, RunningMS, ...
err = client.StopQuery(ctx, running[0].ID)
stopped, err := client.StopQueries(ctx, "shop-backend")
```

### Go: more ways to search

```go
hits, err = products.Like("sku-1").TopK(5).Do(ctx)            // near a stored document
hits, err = products.Query(vector...).Offset(10).Do(ctx)      // next page
hits, err = products.Query(vector...).MinScore(0.7).Do(ctx)   // only good matches
```

### Go: several vectors per document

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

## Java

Java 17 or newer.

```xml
<dependency>
  <groupId>dev.asterdb</groupId>
  <artifactId>aster-client</artifactId>
  <version>1.10.3</version>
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

### Java: columns and full-text search

```java
import static dev.asterdb.Filter.*;

Collection shop =
    aster.newCollection("shop")
        .dimension(384)
        .column("title", ColumnType.STRING, c -> c.stemmer(Stemmer.ENGLISH).englishStopwords())
        .column("brand", ColumnType.STRING)
        .column("price", ColumnType.FLOAT)
        .column("terms", ColumnType.SPARSE)
        .ttl(Duration.ofDays(30))      // vanish after that, unless a document says otherwise
        .create();

shop.upsert(
    Document.builder("sku-1")
        .vector(vector)
        .column("title", "Brass desk lamp")
        .column("brand", "acme")
        .column("price", 49.5)
        .column("terms", SparseVector.of(Map.of(17, 0.8, 4211, 0.3)))
        .ttl(Duration.ofHours(1))
        .build());

shop.match("title", "desk lamp").run();                               // words
shop.match("terms", SparseVector.of(Map.of(17, 1.2))).run();          // a sparse vector
shop.query(vector).match("title", "lamp", m -> m.weight(2)).run();    // both in one

List<Group> offers =
    shop.query(vector)
        .where(lt("price", 60).and(in("brand", "acme", "other")))
        .sort("price")
        .groupBy("brand")                                             // the best of each
        .aggregate("offers", Aggregate.count())
        .aggregate("cheapest", Aggregate.min("price"))
        .select("title", "price")
        .runGroups();
for (Group group : offers) {
  Double price = group.hits().get(0).columns().getDouble("price");
  System.out.println(group.value() + " " + group.aggregates() + " " + price);
}
```

See what is running, and stop it:

```java
AsterClient aster = AsterClient.builder().url(url).name("shop-backend").build();
List<RunningQuery> running = aster.queries(); // id, client, collection, operation, running time
aster.stopQueries("shop-backend");
```

### Java: more ways to search

```java
products.like("sku-1").topK(5).run();         // near a stored document
products.query(vector).offset(10).run();      // next page
products.query(vector).minScore(0.7).run();   // only good matches
```

### Java: several vectors per document

```java
Collection shop =
    aster.newCollection("shop")
        .vector("title", 384)
        .vector("image", 512, v -> v.metric(Metric.L2).index(Index.IVF).encoding(Encoding.INT8))
        .create();

shop.upsert(Document.builder("sku-1").vector("title", title).vector("image", image).build());

List<Hit> both = shop.query("title", title).vector("image", image).weight("title", 2).run();
both.get(0).scores();                         // {title=0.93, image=-0.2}

shop.query("title", title).run();             // only one of them
shop.like("sku-1").fields("image").run();
```

`fusion(Fusion.SCORE)` combines the scores themselves instead of the positions.

## Kotlin

JVM 17 or newer, Kotlin 2.1 or newer.

```kotlin
implementation("dev.asterdb:aster-client-kotlin:1.10.3")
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

### Kotlin: columns and full-text search

```kotlin
val shop = aster.createCollection("shop", dimension = 384) {
    column("title", ColumnType.STRING) {
        stemmer = Stemmer.ENGLISH
        englishStopwords = true
    }
    column("brand", ColumnType.STRING)
    column("price", ColumnType.FLOAT)
    column("terms", ColumnType.SPARSE)
    ttl = 30.days // vanish after that, unless a document says otherwise
}

shop.upsert("sku-1", vector) {
    columns("title" to "Brass desk lamp", "brand" to "acme", "price" to 49.5)
    columns("terms" to sparseVector(17 to 0.8, 4211 to 0.3))
    ttl = 1.hours
}

shop.search { match("title", "desk lamp") }                  // words
shop.search { match("terms", sparseVector(17 to 1.2)) }      // a sparse vector
shop.search(vector) { match("title", "lamp", weight = 2.0) } // both in one

val offers = shop.search(vector) {
    where { "price" lt 60; "brand" isIn listOf("acme", "other") }
    sort("price")
    groupBy("brand")                                         // the best of each
    aggregate("offers" to count(), "cheapest" to min("price"))
    select("title", "price")
}
for (group in offers.groups) {
    println("${group.value} ${group.aggregates} ${group.hits[0].columns.getDouble("price")}")
}
```

See what is running, and stop it:

```kotlin
val aster = Aster(url) { name = "shop-backend" }
val running = aster.queries() // id, client, collection, operation, running time
aster.stopQueries("shop-backend")
```

### Kotlin: more ways to search

```kotlin
products.searchLike("sku-1") { topK = 5 }   // near a stored document
products.search(vector) { offset = 10 }     // next page
products.search(vector) { minScore = 0.7 }  // only good matches
```

### Kotlin: several vectors per document

```kotlin
val shop = aster.createCollection("shop") {
    vector("title", dimension = 384)
    vector("image", dimension = 512, metric = Metric.L2) {
        index = Index.IVF
        encoding = Encoding.INT8
    }
}

shop.upsert("sku-1", mapOf("title" to title, "image" to image)) { tag("sale") }

val both = shop.search(mapOf("title" to title, "image" to image)) { weight("title", 2.0) }
both.forEach { println("${it.id} ${it.scores}") } // {title=0.93, image=-0.2}

shop.search(mapOf("title" to title))              // only one of them
shop.searchLike("sku-1") { fields("image") }
```

`fusion = Fusion.SCORE` combines the scores themselves instead of the positions.

## Scala

For Scala 2.13 and 3. Pick the module for your effect:

```scala
libraryDependencies += "dev.asterdb" %% "aster-client-scala" % "1.10.3" // Future
libraryDependencies += "dev.asterdb" %% "aster-client-cats" % "1.10.3"  // cats-effect
libraryDependencies += "dev.asterdb" %% "aster-client-zio" % "1.10.3"   // ZIO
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

### Scala: columns and full-text search

```scala
val title = TextSearch(stemmer = Stemmer.English, englishStopwords = true)
val settings = Settings()
  .withColumn("title", ColumnSettings(ColumnType.String).searchable(title))
  .withColumn("brand", ColumnType.String)
  .withColumn("price", ColumnType.Float)
  .withColumn("terms", ColumnType.Sparse)
  .withTtl(30.days) // vanish after that, unless a document says otherwise

val lamp = Document("sku-1", vector)
  .having("title" -> "Brass desk lamp", "brand" -> "acme", "price" -> 49.5)
  .having("terms" -> Value.sparse(17 -> 0.8, 4211 -> 0.3))
  .expiringAfter(1.hour)

val offers = Query(vector)
  .filteredBy(Column("price") < 60 && Column("brand").in("acme", "other"))
  .sortedBy("price")
  .groupedBy("brand") // the best of each
  .computing("offers" -> Aggregate.Count, "cheapest" -> Aggregate.Min("price"))
  .selecting("title", "price")

for {
  shop   <- aster.createCollection("shop", 384, Metric.Cosine, settings)
  _      <- shop.upsert(lamp)
  words  <- shop.search(Query.matching(Match("title", "desk lamp")))
  sparse <- shop.search(Query.matching(Match("terms", Value.sparse(17 -> 1.2))))
  both   <- shop.search(Query(vector).matching(Match("title", "lamp", weight = 2)))
  groups <- shop.searchGroups(offers)
} yield groups.map(g => (g.value, g.aggregates, g.hits.head.columns("price").asDouble))
```

See what is running, and stop it:

```scala
val aster = AsterClient(url, name = Some("shop-backend"))
for {
  running <- aster.queries // id, client, collection, operation, running time
  stopped <- aster.stopQueries("shop-backend")
} yield (running, stopped)
```

### Scala: more ways to search

```scala
products.search(Query.like("sku-1").top(5))           // near a stored document
products.search(Query(vector).skipping(10))           // next page
products.search(Query(vector).scoringAtLeast(0.7))    // only good matches
```

### Scala: several vectors per document

```scala
val vectors = Map(
  "title" -> VectorSettings(384),
  "image" -> VectorSettings(512, Metric.L2).withIndex(Index.Ivf).withEncoding(Encoding.Int8)
)
val near = Query.named("title" -> title, "image" -> image).weighted("title" -> 2.0)

for {
  shop  <- aster.createCollection("shop", vectors)
  _     <- shop.upsert(Document.named("sku-1", "title" -> title, "image" -> image).tagged("sale"))
  both  <- shop.search(near) // both.head.scores: Map(title -> 0.93, image -> -0.2)
  one   <- shop.search(Query.named("title" -> title))
  alike <- shop.search(Query.like("sku-1").comparing("image"))
} yield (both, one, alike)
```

`fusedBy(Fusion.Score)` combines the scores themselves instead of the positions.

## C++

C++20 on Linux and macOS. The client is one header,
[`aster_client.h`](../../clients/cpp/aster_client.h): copy it into your project, or
use CMake:

```cmake
include(FetchContent)
FetchContent_Declare(aster GIT_REPOSITORY https://github.com/cenkcorapci/Aster
                     GIT_TAG v1.10.3 GIT_SHALLOW TRUE SOURCE_SUBDIR clients/cpp)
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

### C++: columns and full-text search

```cpp
Collection shop = aster.NewCollection("shop")
                      .Dimension(384)
                      .Column("title", {.type = "string", .search = true, .stemmer = "english"})
                      .Column("brand", "string")
                      .Column("price", "float")
                      .Column("terms", "sparse")
                      .Ttl(std::chrono::hours(24 * 30))  // unless a document says otherwise
                      .Create();

shop.Upsert(Document::Builder("sku-1")
                .Vector(vector)
                .Column("title", "Brass desk lamp")
                .Column("brand", "acme")
                .Column("price", 49.5)
                .Column("terms", SparseVector{{17, 0.8f}, {4211, 0.3f}})
                .Ttl(std::chrono::hours(1))
                .Build());

shop.Match("title", "desk lamp").Run();                               // words
shop.Match("terms", SparseVector{{17, 1.2f}}).Run();                  // a sparse vector
shop.Query(vector).Match("title", "lamp", {.weight = 2}).Run();       // both in one

std::vector<Group> offers = shop.Query(vector)
                                .Where(Column("price") < 60 && Column("brand").In({"acme", "other"}))
                                .SortBy({"price"})
                                .GroupBy("brand")  // the best of each
                                .Aggregate("offers", "count")
                                .Aggregate("cheapest", "min", "price")
                                .Select({"title", "price"})
                                .RunGroups();
for (const Group& group : offers)
  std::cout << group.value.Text() << ' ' << group.aggregates.at("cheapest").Float() << ' '
            << group.hits.at(0).columns.at("title").Text() << '\n';
```

See what is running, and stop it:

```cpp
Client aster = Client::Builder().Url(url).Name("shop-backend").Build();
for (const RunningQuery& query : aster.Queries()) std::cout << query.id << ' ' << query.client << '\n';
aster.StopQueries("shop-backend");
```

### C++: more ways to search

```cpp
products.Like("sku-1").TopK(5).Run();        // near a stored document
products.Query(vector).Offset(10).Run();     // next page
products.Query(vector).MinScore(0.7).Run();  // only good matches
```

### C++: several vectors per document

```cpp
Collection shop =
    aster.NewCollection("shop")
        .Vector("title", {.dimension = 384})
        .Vector("image", {.dimension = 512, .metric = "l2", .index = "ivf", .encoding = "int8"})
        .Create();

shop.Upsert(Document::Builder("sku-1").Vector("title", title).Vector("image", image).Build());

for (const Hit& hit : shop.Query("title", title).Vector("image", image).Weight("title", 2).Run()) {
  std::cout << hit.id << ' ' << hit.score << '\n';
  for (const auto& [name, score] : hit.scores)  // image -0.2, title 0.93
    std::cout << "  " << name << ' ' << score << '\n';
}

shop.Query("title", title).Run();  // only one of them
shop.Like("sku-1").Field("image").Run();
```

C++ has no TLS, so `https://` URLs need OpenSSL: set `ASTER_CLIENT_TLS=ON` in
CMake, or define `ASTER_CLIENT_TLS` and link `-lssl -lcrypto`. In Bazel the
target is `//clients/cpp:aster_client`.

This is the remote client. To run the engine inside your process use
[`aster::Db`](database-management.md).

## Columns and full-text search

Documents can have typed values, which searches find, filter, sort, group and return. What they
mean and all settings are in [columns](../columns.md). In every language there are:

| Step | What it does |
| --- | --- |
| column | When creating a collection: a name, a type, and for strings and texts whether to search them |
| columns of a document | Values by name. Bignumbers are text or the exact type of the language, sparse vectors indices with weights |
| match | Search the words of a column, or a sparse one, alone or together with vectors |
| where, sort, group by, aggregate | Refine the best candidates |
| select | Which columns the hits have |
| ttl | Of a document, or for all documents of a collection |

## Configuration and management

Every client takes these settings when it creates a collection. The names follow
each language's style.

| Setting | Default | Meaning | Change later |
| --- | --- | --- | --- |
| `metric` | `cosine` | `cosine`, `dot`, `l2`, `l1`, `hamming` or `jaccard` ([compared](http-api.md#metrics)) | no |
| `index` | `hnsw` | `hnsw`, `ivf` or `flat` ([compared](http-api.md#indexes)) | no |
| `encoding` | `float32` | `float32`, `float16`, `int10`, `int8` or `binary` ([compared](http-api.md#encodings)) | no |
| `hnsw_m` | 16 | Links per node of the search graph: more finds more and takes more memory | no |
| `hnsw_ef_construction` | 128 | Effort of building the graph | no |
| `hnsw_ef_search` | 64 | `ef search` of searches that give none | yes |
| `ivf_lists` | √vectors | Lists per segment of an `ivf` index | no |
| `ivf_probes` | a tenth, at least 8 | Lists read by searches that give no `probes` | yes |
| `columns` | none | Typed values of documents, see [columns](../columns.md) | no |
| `ttl_seconds` | 0 | Documents vanish after this time | yes, for new ones |
| `max_vectors` | 0 | Most documents | yes |
| `memory_budget_bytes` | 0 | Most memory for writes that are not on disk yet | yes |
| `max_qps` | 0 | Most searches per second | yes |
| `storage_quota_bytes` | 0 | Largest size of the vectors (count × dimension × 4 bytes) and the stored columns | yes |
| `replication_factor` | the server's, normally 3 | Number of replicas | yes, in a cluster since 1.10.3 |
| `datacenters` | automatic placement | Replica counts by data center | yes, in a cluster since 1.10.3 |
| `write_consistency` | `quorum` | How many copies a write waits for | yes, in a cluster since 1.10.3 |
| `read_consistency` | `quorum` | How many copies a read or a search asks | yes, in a cluster since 1.10.3 |
| `virtual_nodes` | 1 | [Parts](../cluster.md#virtual-nodes) with independent replica placement | yes, since 1.10.3 |

- A limit of 0 means unlimited. A request over a limit fails with HTTP status 429.
- `configure` needs server 1.6.0 or newer. Settings survive a restart and omitted
  settings retain their values. Replica moves and resizes continue in the background.
- Creating a collection that exists changes nothing, whatever settings you give. Use
  `configure`. For another dimension, metric, index or encoding, create a new
  collection.
- `compact` reclaims the space of deleted documents. Flush first to include recent
  deletes, and raise the client's timeout for large collections. The server also
  merges segments on its own, so this is rarely needed.
- Settings of the whole server, such as the write-ahead log and the automatic
  merges, are in its [configuration file](../server-config.md) and need a restart.

## Clusters

Each collection in a cluster has its own replication factor and consistency defaults.
A handle with a consistency override applies that level to requests made through the handle.
Since 1.10.3, the clients also accept `local_one`, `local_quorum` and `each_quorum`.
A client can be given several addresses. It uses the first, and tries the next only if it
cannot connect. An HTTP error is not retried.

[Cluster documentation](../cluster.md)

| Language | Create a collection on 3 nodes | Another level for one request |
| --- | --- | --- |
| Python | `.replication(3, write="quorum", read="one")` | `products.with_consistency("all").get("sku-1")` |
| JavaScript | `replicationFactor(3), writeConsistency("quorum"), readConsistency("one")` | `products.withConsistency("all").get("sku-1")` |
| Rust | `Settings::new().replication_factor(3).read_consistency(Consistency::One)` | `products.with_consistency(Consistency::All).get("sku-1")` |
| Go | `aster.ReplicationFactor(3), aster.ReadConsistency(aster.ConsistencyOne)` | `products.WithConsistency(aster.ConsistencyAll).Get(ctx, "sku-1")` |
| Java | `.replicationFactor(3).readConsistency(Consistency.ONE)` | `products.withConsistency(Consistency.ALL).get("sku-1")` |
| Kotlin | `{ replicationFactor = 3; readConsistency = Consistency.ONE }` | `products.withConsistency(Consistency.ALL).get("sku-1")` |
| Scala | `Settings().withReplicationFactor(3).withReadConsistency(Consistency.One)` | `products.withConsistency(Consistency.All).get("sku-1")` |
| C++ | `.ReplicationFactor(3).ReadConsistency("one")` | `products.WithConsistency("all").Get("sku-1")` |

For example, in Python:

```python
products = (
    client.new_collection("products")
    .dimension(384)
    .replication(3, write="quorum", read="one")
    .create()
)
products.with_consistency("one").query(vector).run()   # only here
client.cluster()["nodes"]                              # who is up
```

Use a separate configuration call to start changing the number of virtual nodes.
Collection info reports `resizing_to` while the new layout is being prepared. The
resize is complete when `virtual_nodes` reports the target and `resizing_to` is absent.

| Language | Resize a collection to 32 parts | Start draining `node-3` |
| --- | --- | --- |
| Python | `products.configure(virtual_nodes=32)` | `client.remove_node("node-3")` |
| JavaScript | `await products.configure(virtualNodes(32))` | `await client.removeNode("node-3")` |
| Rust | `products.configure(Settings::new().virtual_nodes(32)).send()?` | `client.remove_node("node-3", false).send()?` |
| Go | `products.Configure(ctx, aster.VirtualNodes(32))` | `client.RemoveNode(ctx, "node-3", false)` |
| Java | `products.configure().virtualNodes(32).apply()` | `client.removeNode("node-3")` |
| Kotlin | `products.configure { virtualNodes = 32 }` | `client.removeNode("node-3")` |
| Scala | `products.configure(Settings().withVirtualNodes(32))` | `client.removeNode("node-3")` |
| C++ | `products.Configure().VirtualNodes(32).Apply()` | `client.RemoveNode("node-3")` |

For multi-zone placement, pass a map of data-center names to replica counts. Use
`datacenters` on create or configure, `Datacenters` in Go and C++, or
`withDatacenters` in Scala. The total replica count is the sum of the map.

Poll cluster state from a remaining node while a node drains. Its membership
state is `leaving` until it disappears from the member list.

Requests fail with status 503 if too few copies respond for the selected level.
[Consistency guarantees](../consistency.md)

## Thrift

`aster serve-rpc` speaks the binary protocol in
[`aster.thrift`](../../aster/rpc/aster.thrift).
`bazel build //clients:thrift_stubs` generates stubs for it; the clients above
do not use them.
