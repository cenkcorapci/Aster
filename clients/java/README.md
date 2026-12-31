# aster-client (Java)

Java client for the [Aster](https://github.com/cenkcorapci/Aster) vector database. No dependencies.

Java 17 or newer.

```xml
<dependency>
  <groupId>dev.asterdb</groupId>
  <artifactId>aster-client</artifactId>
  <version>1.10.4</version>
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

## Columns and full-text search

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

Values have getters with a type, such as `getLong`, `getDouble`, `getDecimal` and `getSparse`, which
return null if there is no value. No digits of large numbers are lost. Exact decimals are written
as a `BigDecimal`. A collection with columns needs no `dimension`; its documents then have no vector.
`run()` returns the hits, `runGroups()` the same hits in their groups.

What the types and settings mean: [columns](https://github.com/cenkcorapci/Aster/blob/main/docs/columns.md)
(server 1.9.0 or newer).

See what is running, and stop it:

```java
AsterClient aster = AsterClient.builder().url(url).name("shop-backend").build();
List<RunningQuery> running = aster.queries(); // id, client, collection, operation, running time
aster.stopQueries("shop-backend");
```

## More ways to search

```java
products.like("sku-1").topK(5).run();         // near a stored document
products.query(vector).offset(10).run();      // next page
products.query(vector).minScore(0.7).run();   // only good matches
```

## Several vectors per document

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

## Configure and manage

```java
Collection products =
    aster.newCollection("products")
        .dimension(384)
        .metric(Metric.COSINE)         // L2, DOT, L1, HAMMING, JACCARD
        .index(Index.HNSW)             // IVF, FLAT
        .encoding(Encoding.FLOAT32)    // FLOAT16, INT10, INT8, BINARY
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
Changing a collection needs server 1.6.0 or newer; indexes, encodings, several vectors,
`like`, `offset` and `minScore` need 1.7.0.

In a `CollectionInfo`, a metric, index or encoding is `UNKNOWN` if each named vector has its own
(see `vectors()`), or if this client does not know it.

## Clusters

Set the default consistency when creating a collection. In a cluster, virtual nodes split
a collection into parts with their own replica placement. Aster 1.10.3 supports resizing
those parts, changing replication or consistency defaults, and checking membership.

[Cluster documentation](https://github.com/cenkcorapci/Aster/blob/main/docs/cluster.md)

```java
Collection products = aster.newCollection("products").dimension(384)
    .replicationFactor(3).readConsistency(Consistency.ONE).virtualNodes(16).create();
products.withConsistency(Consistency.QUORUM).get("sku-1"); // for one request
List<Cluster.Node> nodes = aster.cluster().nodes(); // and their state
String text = aster.metrics(); // Prometheus text
AsterClient again = AsterClient.builder().urls("http://127.0.0.1:8080", "http://127.0.0.1:8081").build();
```

To change the number of parts of a running collection, configure the new count. Collection info
reports the target in `resizingTo()` while the resize is in progress.

```java
CollectionInfo info = products.configure().virtualNodes(32).apply();
```

A collection can specify a copy count for each data center. Cluster state reports each
node's data center, rack and membership state. Request consistency also accepts
`local_one`, `local_quorum` and `each_quorum`.

```java
products.configure().datacenters(Map.of("west", 1, "east", 1)).apply();
products.withConsistency(Consistency.LOCAL_QUORUM).get("sku-1");
```

Start draining a node before taking it offline. Poll cluster state until the node leaves.

```java
aster.removeNode("node-3");
```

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
