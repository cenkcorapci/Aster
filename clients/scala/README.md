# Aster Scala clients

Scala clients for the [Aster](https://github.com/cenkcorapci/Aster) vector database. The cats-effect and ZIO modules depend on those libraries; nothing else does.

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

## Configure and manage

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

The settings and their limits are in the
[client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md#configuration-and-management).
Changing a collection needs server 1.6.0 or newer.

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
