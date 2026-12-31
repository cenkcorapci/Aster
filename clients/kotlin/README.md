# aster-client-kotlin

Kotlin client for the [Aster](https://github.com/cenkcorapci/Aster) vector database. It builds on
the [Java client](https://github.com/cenkcorapci/Aster/tree/main/clients/java) and needs nothing but the Kotlin standard library.

JVM 17 or newer, Kotlin 2.1 or newer.

```kotlin
implementation("dev.asterdb:aster-client-kotlin:1.10.4")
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

## Columns and full-text search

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

Values have getters with a type, such as `getLong`, `getDouble`, `getDecimal` and `getSparse`, which
return null if there is no value. No digits of large numbers are lost. Exact decimals are written
as a `BigDecimal`. A collection with columns needs no `dimension`: `aster.createCollection("texts") { … }`,
and its documents no vector: `upsert("1") { columns(…) }`.

What the types and settings mean: [columns](https://github.com/cenkcorapci/Aster/blob/main/docs/columns.md)
(server 1.9.0 or newer).

See what is running, and stop it:

```kotlin
val aster = Aster(url) { name = "shop-backend" }
val running = aster.queries() // id, client, collection, operation, running time
aster.stopQueries("shop-backend")
```

## More ways to search

```kotlin
products.searchLike("sku-1") { topK = 5 }   // near a stored document
products.search(vector) { offset = 10 }     // next page
products.search(vector) { minScore = 0.7 }  // only good matches
```

## Several vectors per document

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

## Configure and manage

```kotlin
// Metrics: COSINE, L2, DOT, L1, HAMMING, JACCARD
val products = aster.createCollection("products", dimension = 384, metric = Metric.COSINE) {
    index = Index.HNSW            // IVF, FLAT
    encoding = Encoding.FLOAT32   // FLOAT16, INT10, INT8, BINARY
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

The settings and their limits are in the
[client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md#configuration-and-management).
Changing a collection needs server 1.6.0 or newer; indexes, encodings, several vectors,
`searchLike`, `offset` and `minScore` need 1.7.0.

In a `CollectionInfo`, a metric, index or encoding is `UNKNOWN` if each named vector has its own
(see `vectors`), or if this client does not know it.

## Clusters

Set the default consistency when creating a collection. In a cluster, virtual nodes split
a collection into parts with their own replica placement. Aster 1.10.3 supports resizing
those parts, changing replication or consistency defaults, and checking membership.

[Cluster documentation](https://github.com/cenkcorapci/Aster/blob/main/docs/cluster.md)

```kotlin
val products = aster.createCollection("products", dimension = 384) {
    replicationFactor = 3
    readConsistency = Consistency.ONE
    virtualNodes = 16
}
products.withConsistency(Consistency.QUORUM).get("sku-1") // for one request
val nodes = aster.cluster().nodes() // and their state
val text = aster.metrics() // Prometheus text
val again = Aster("http://127.0.0.1:8080") { urls = listOf("http://127.0.0.1:8081") }
```

To change the number of parts of a running collection, configure the new count. Collection info
reports the target in `resizingTo()` while the resize is in progress.

```kotlin
val info = products.configure { virtualNodes = 32 }
```

A collection can specify a copy count for each data center. Cluster state reports each
node's data center, rack and membership state. Request consistency also accepts
`local_one`, `local_quorum` and `each_quorum`.

```kotlin
products.configure { datacenters = mapOf("west" to 1, "east" to 1) }
products.withConsistency(Consistency.LOCAL_QUORUM).get("sku-1")
```

Start draining a node before taking it offline. Poll cluster state until the node leaves.

```kotlin
aster.removeNode("node-3")
```

## API key and errors

Pass a key with `Aster(url) { apiKey = "..." }`. Failures are `AsterException` with the HTTP status.
Cancelling a coroutine does not abort a request that was already sent; the `timeout` bounds it.

More: [client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md).

## Tests

From a checkout of the repository, against a real server:

```bash
bazel build //aster/cli:aster
./scripts/test-clients.sh jvm
```

License: AGPL-3.0-or-later.
