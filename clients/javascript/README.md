# @asterdb/client

JavaScript / TypeScript client for the [Aster](https://github.com/cenkcorapci/Aster) vector database. No dependencies.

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

## Columns and full-text search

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

What the types and settings mean: [columns](https://github.com/cenkcorapci/Aster/blob/main/docs/columns.md)
(server 1.9.0 or newer).

## More ways to search

```ts
import { like, minScore, offset } from "@asterdb/client";

await products.search(like("sku-1"), topK(5));   // near a stored document
await products.search(vector, offset(10));       // next page
await products.search(vector, minScore(0.7));    // only good matches
```

## Several vectors per document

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

## Configure and manage

```ts
import { efSearch, encoding, hnswEfConstruction, hnswM, index, maxVectors } from "@asterdb/client";

const products = await aster.createCollection(
  "products", 384,
  "cosine",              // l2, dot, l1, hamming, jaccard
  index("hnsw"),         // ivf, flat
  encoding("float32"),   // float16, int10, int8, binary
  hnswM(32), hnswEfConstruction(200), maxVectors(1_000_000));

await products.configure(maxVectors(2_000_000), efSearch(128)); // while it is in use
const { dimension, hnswM: links } = await products.info();
const { vectors, segments } = await products.stats();
await products.flush();
await products.compact();

await aster.listCollections();
await aster.usage();
await aster.flushAll();
```

The settings and their limits are in the
[client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md#configuration-and-management).
`ivfLists` and `ivfProbes` tune an `ivf` index, and `probes` a single search of it.
Changing a collection needs server 1.6.0 or newer; indexes, encodings, several vectors,
`like`, `offset` and `minScore` need 1.7.0.

## Clusters

Set the default consistency when creating a collection. In a cluster, virtual nodes split
a collection into parts with their own replica placement. Aster 1.10.3 supports resizing
those parts, changing replication or consistency defaults, and checking membership.

[Cluster documentation](https://github.com/cenkcorapci/Aster/blob/main/docs/cluster.md)

```ts
const products = await aster.createCollection(
  "products", 384, "cosine",
  replicationFactor(3), writeConsistency("quorum"), readConsistency("one"), virtualNodes(16));
await products.withConsistency("quorum").get("sku-1"); // for one request
const { nodes } = await aster.cluster(); // and their state
const text = await aster.metrics(); // Prometheus text
const again = connect(["http://127.0.0.1:8080", "http://127.0.0.1:8081"]);
```

To change the number of parts of a running collection, configure the new count. Collection info
reports the target in `resizingTo` while the resize is in progress.

```ts
const info = await products.configure(virtualNodes(32));
```

A collection can specify a copy count for each data center. Cluster state reports each
node's data center, rack and membership state. Request consistency also accepts
`local_one`, `local_quorum` and `each_quorum`.

```ts
await products.configure(datacenters({ west: 1, east: 1 }));
await products.withConsistency("local_quorum").get("sku-1");
```

Start draining a node before taking it offline. Poll cluster state until the node leaves.

```ts
await aster.removeNode("node-3");
```

## API key and errors

Pass a key with `connect(url, { apiKey })`. Failures are a rejection with `AsterError`, which has the HTTP `status`; network failures reject as `fetch` does.

More: [client tutorial](https://github.com/cenkcorapci/Aster/blob/main/docs/tutorials/client-libraries.md).

## Tests

From a checkout of the repository, against a real server:

```bash
bazel build //aster/cli:aster
./scripts/test-clients.sh javascript
```

License: AGPL-3.0-or-later.
