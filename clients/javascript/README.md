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
  encoding("float32"),   // float16, int8, binary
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

In a [cluster](https://github.com/cenkcorapci/Aster/blob/main/docs/cluster.md) (server 1.8.0 or
newer), replication and consistency (`one`, `quorum`, `all`) are set per collection, and can be
changed while it is in use:

```ts
const products = await aster.createCollection(
  "products", 384, "cosine", replicationFactor(3), readConsistency("one"));
await products.configure(replicationFactor(2), writeConsistency("all"));
await products.withConsistency("quorum").get("sku-1"); // for one request
const { nodes } = await aster.cluster(); // and their state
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
