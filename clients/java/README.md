# aster-client (Java)

Java client for the [Aster](https://github.com/cenkcorapci/Aster) vector database. No dependencies.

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

## Configure and manage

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

The settings and their limits are in the
[client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md#configuration-and-management).
Changing a collection needs server 1.6.0 or newer.

## API key and errors

Pass a key with `.apiKey("...")` on the builder. Failures are `AsterException` with the HTTP status.

More: [client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md).

## Tests

From a checkout of the repository, against a real server:

```bash
bazel build //aster/cli:aster
./scripts/test-clients.sh jvm
```

License: AGPL-3.0-or-later.
