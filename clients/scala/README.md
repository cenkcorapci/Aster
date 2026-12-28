# Aster Scala clients

Scala clients for the [Aster](https://github.com/cenkcorapci/Aster) vector database. The cats-effect and ZIO modules depend on those libraries; nothing else does.

For Scala 2.13 and 3. Pick the module for your effect:

```scala
libraryDependencies += "dev.asterdb" %% "aster-client-scala" % "1.5.0" // Future
libraryDependencies += "dev.asterdb" %% "aster-client-cats" % "1.5.0"  // cats-effect
libraryDependencies += "dev.asterdb" %% "aster-client-zio" % "1.5.0"   // ZIO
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
