# Aster Scala clients

Scala clients for the [Aster](https://github.com/cenkcorapci/Aster) vector database. The cats-effect and ZIO modules depend on those libraries; nothing else does.

For Scala 2.13 and 3. Pick the module for your effect:

```scala
libraryDependencies += "dev.asterdb" %% "aster-client-scala" % "1.10.2" // Future
libraryDependencies += "dev.asterdb" %% "aster-client-cats" % "1.10.2"  // cats-effect
libraryDependencies += "dev.asterdb" %% "aster-client-zio" % "1.10.2"   // ZIO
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

## Columns and full-text search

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

Strings, numbers and booleans become a `Value` by themselves. `asLong`, `asDouble`, `asDecimal`,
`asString` and `asSparse` read one. No digits of large numbers are lost. A collection with columns needs
no dimension: `createCollection("texts", settings)`, and its documents no vector:
`Document.columns("1", "body" -> "hello")`. `search` returns the hits, `searchGroups` the same hits in
their groups.

What the types and settings mean: [columns](https://github.com/cenkcorapci/Aster/blob/main/docs/columns.md)
(server 1.9.0 or newer).

See what is running, and stop it:

```scala
val aster = AsterClient(url, name = Some("shop-backend"))
for {
  running <- aster.queries // id, client, collection, operation, running time
  stopped <- aster.stopQueries("shop-backend")
} yield (running, stopped)
```

## More ways to search

```scala
products.search(Query.like("sku-1").top(5))           // near a stored document
products.search(Query(vector).skipping(10))           // next page
products.search(Query(vector).scoringAtLeast(0.7))    // only good matches
```

## Several vectors per document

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

## Configure and manage

```scala
// Metrics: Cosine, L2, Dot, L1, Hamming, Jaccard
val settings = Settings()
  .withIndex(Index.Hnsw)          // Ivf, Flat
  .withEncoding(Encoding.Float32) // Float16, Int10, Int8, Binary
  .withHnswM(32)
  .withHnswEfConstruction(200)
  .withMaxVectors(1000000)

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

The settings and their limits are in the
[client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md#configuration-and-management).
Changing a collection needs server 1.6.0 or newer; indexes, encodings, several vectors,
`Query.like`, `skipping` and `scoringAtLeast` need 1.7.0.

In a `CollectionInfo`, a metric, index or encoding is `Unknown` if each named vector has its own
(see `vectors`), or if this client does not know it.

## Clusters

Set the default consistency when creating a collection. In a cluster, virtual nodes split
a collection into parts with their own replica placement. Aster 1.10.3 supports resizing
those parts, changing replication or consistency defaults, and checking membership.

[Cluster documentation](https://github.com/cenkcorapci/Aster/blob/main/docs/cluster.md)

```scala
val settings =
  Settings().withReplicationFactor(3).withReadConsistency(Consistency.One).withVirtualNodes(16)
for {
  products <- aster.createCollection("products", 384, Metric.Cosine, settings)
  doc      <- products.withConsistency(Consistency.Quorum).get("sku-1") // for one request
  cluster  <- aster.cluster // the nodes and their state
  text     <- aster.metrics // Prometheus text
} yield (cluster.nodes, text)
val again = AsterClient.of(Seq("http://127.0.0.1:8080", "http://127.0.0.1:8081"))
```

To change the number of parts of a running collection, configure the new count. Collection info
reports the target in `resizingTo` while the resize is in progress.

```scala
products.configure(Settings().withVirtualNodes(32))
```

A collection can specify a copy count for each data center. Cluster state reports each
node's data center, rack and membership state. Request consistency also accepts
`local_one`, `local_quorum` and `each_quorum`.

```scala
products.configure(Settings().withDatacenters(Map("west" -> 1, "east" -> 1)))
products.withConsistency(Consistency.LocalQuorum).get("sku-1")
```

Start draining a node before taking it offline. Poll cluster state until the node leaves.

```scala
aster.removeNode("node-3")
```

## API key and errors

Pass a key with `AsterClient(url, apiKey = Some("..."))`. Failures are `AsterException` with the HTTP status.

More: [client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md).

## Tests

From a checkout of the repository, against a real server:

```bash
bazel build //aster/cli:aster
./scripts/test-clients.sh jvm
```

License: AGPL-3.0-or-later.
