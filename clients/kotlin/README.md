# aster-client-kotlin

Kotlin client for the [Aster](https://github.com/cenkcorapci/Aster) vector database. It builds on
the [Java client](https://github.com/cenkcorapci/Aster/tree/main/clients/java) and needs nothing but the Kotlin standard library.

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

## Configure and manage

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

The settings and their limits are in the
[client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md#configuration-and-management).
Changing a collection needs server 1.6.0 or newer.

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
